/* dtmf.inc.c — DTMF over DMR.
 *
 * What this is: stock's own use of SCT field 0x08 (VOCODER_TONE): the tone is synthesised inside the vocoder, so it
 * enters the AMBE stream and the far end hears it. It is a Tone Data change, not a new mechanism — sct.inc.c already
 * drives the field and its bytes are gated against the D878 (check_vocoder_tone.py). This file owns the two things
 * the wire layer must not: the digit map and the sequencing. Interface: cmd_dtmf (console), which sends into a live
 * over and never keys the PA itself.
 *
 * No crypto cost: tone frames arrive on CHAN_D looking like any other voice frame, so the TX relay encrypts them
 * with no special case. A DTMF digit sent on an encrypted call is encrypted; it is not a side channel.
 *
 * Stock has no duration constant to copy, which is why these timing numbers are not stock's. Stock's tone player
 * gates the tone on, loops on a predicate, and gates it off when that loop exits, so the length of the tone is
 * however long that loop runs — there is no millisecond value in the send path to take. What that predicate is has
 * not been established: it polls a set of bit masks (0x80, 0x100, 0x200 ...) like an event/flag pump, and there is a
 * halfword store of 1300 (0x514) inside the loop body which may be a reload for a timer something else decrements.
 * The narrow statement is: stock's DTMF is one digit per user action, it has no string sender, and the duration is
 * not a constant that can be read off (R-R1).
 *
 * Declared deviation (R-R2's four bars), 3 of 4 met:
 *   (1) stock's mechanism is RE'd and its purpose stated — above;
 *   (2) the reason: a machine-sent string needs a duration and stock supplies none, while the receiving end is a
 *       standard DTMF decoder — so the floor comes from ITU-T Q.23/Q.24, 40 ms minimum tone and 40 ms minimum
 *       pause, and the defaults sit at 3x and 1.5x that;
 *   (3) not met: no bench measurement — this field has not yet been heard to do anything, DTMF or otherwise. The
 *       bench experiment is named at the bottom of this comment;
 *   (4) the way back: the counts are command arguments, so a bench can sweep them without a reflash.
 *
 * The unit is a frame, not a millisecond, deliberately. What reaches the air is AMBE frames, pulled off CHAN_D by
 * dmr_tx_pump(); milliseconds are the derived quantity. The CHAN_D delivery cadence is the 60 ms TDMA slot
 * (mode_dmr.inc.c; the RX predicate's 400 ms window is built on it), so ON=2 frames is ~120 ms aired and GAP=1 is
 * ~60 ms — both comfortably over Q.24's 40 ms floor.
 * Note: aired ms != wall-clock ms. chan_d_recv blocks ~140 ms per frame on this path (mode_dmr.inc.c's un-key note),
 * so a digit costs ~3x its aired duration in key-down. A 32-digit string is therefore ~5.8 s aired and roughly 13 s
 * of key-down: inside the PA interlock (MP_PA_INTERLOCK_S) with a very large margin, which is why the cap is 32.
 *
 * Not proven, restated because it is easy to read this file as a working feature:
 *   · that a far end hears any tone from field 0x08. Design, not measurement.
 *   · that a mid-call cmd 0x0c is accepted at all — stock's SCT command dispatcher refuses cmd 0x0c while a state
 *     byte is 1, and that state has never been identified. A silent result would need that eliminated first, or
 *     the wrong thing gets blamed.
 *   · the RX direction. The vendor spec says field 0x08 also reports a detected DTMF to the MCU, but stock never
 *     queries it and how it would surface is not established. Out of scope here.
 * The experiment: key a plain DMR call into a dummy load, `dtmf 1234`, and decode the audio at the far end.
 * `sct vtone` mid-call is the simpler control — if a single tone is not heard either, the blocker is the field, not
 * the digit map. */

#define DTMF_MAX      32u   /* digits per command — see the key-down budget above */
#define DTMF_ON_DEF    2u   /* frames gated ON  per digit (~120 ms aired) */
#define DTMF_GAP_DEF   1u   /* frames gated OFF between digits (~60 ms aired) */
#define DTMF_FRAMES_MAX 16u /* per-digit cap on either count, so one argument cannot hold the key down */

/* The map, and it is stock's — stock's tone player decodes to exactly this keypad:
 *     key id <=10 -> id-1  (DTMF "0".."9")   ·  11 -> 14 (*)  ·  12 -> 15 (#)
 *     19/20 -> 10/11 (A/B) ·  15/16 -> 12/13 (C/D)  ·  anything else -> 15
 * Stock maps its own key ids; this maps characters, because the entry point is a string rather than a keypad scan.
 * The index order is the shared part and it is what goes on the wire (check_vocoder_tone.py compares it).
 * Returns 0xFF for a character that is not a DTMF key — not 15 ('#'), which is stock's fallback: silently turning a
 * typo into a "#" would send a repeater a command nobody typed. */
static uint8_t dtmf_idx(char c)
{
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0');          /* 0..9  */
    if (c >= 'A' && c <= 'D') return (uint8_t)(10 + (c - 'A'));   /* 10..13 */
    if (c >= 'a' && c <= 'd') return (uint8_t)(10 + (c - 'a'));
    if (c == '*')             return 14u;
    if (c == '#')             return 15u;
    return 0xFFu;
}

static uint32_t g_dtmf_sent   = 0;   /* digits aired since boot — `dtmf` with no args reports it */
static uint32_t g_dtmf_nak    = 0;   /* SCT refused a gate command (either edge) */
static uint32_t g_dtmf_short  = 0;   /* the SCT delivered fewer frames than asked: the digit was short */

/* One digit. Gate on -> air `on_fr` frames -> gate off -> air `gap_fr` frames.
 * Returns 1 if the full duration aired, 0 if it was cut short (abort, or the SCT ran out of frames).
 *
 * The off edge is unconditional. Every early exit below still gates the tone off before returning: a tone left
 * gated on is not a missing digit, it is a radio transmitting a continuous tone until something else happens to
 * clear it. That is the one failure here with a cost beyond "it did not work", so it gets a single exit rather than
 * a return beside each check. */
static int dtmf_send_one(uint8_t idx, uint16_t on_fr, uint16_t gap_fr)
{
    int full = 1;
    if (!sct_vocoder_dtmf(idx, 1)) { g_dtmf_nak++; full = 0; }
    else {
        int got = dmr_tx_pump((int)on_fr);
        if (got < (int)on_fr) { g_dtmf_short++; full = 0; }
    }
    if (!sct_vocoder_dtmf(0, 0)) g_dtmf_nak++;      /* always, on every path */
    if (gap_fr) (void)dmr_tx_pump((int)gap_fr);     /* the inter-digit pause, aired as silence */
    if (full) g_dtmf_sent++;
    return full;
}

/* `dtmf <digits> [on_frames] [gap_frames]` — send a string over the live call.
 *
 * Note: it refuses unless a call is already keyed, and that is a safety property, not a convenience. A command whose
 * name says "send digits" must never key a transmitter. It is also correct on the merits — the field makes the
 * encoder emit a tone frame, so with no stream up there is nothing for the frame to enter and the SCT would ACK a
 * tone that goes nowhere. Stock has the same precondition, reached differently: its keypress router only runs
 * mid-call. */
static void cmd_dtmf(int argc, char *argv[])
{
    if (argc < 2) {
        puts_("dtmf: sent="); putdec(g_dtmf_sent);
        puts_(" naks=");      putdec(g_dtmf_nak);
        puts_(" short=");     putdec(g_dtmf_short);
        puts_("\nusage: dtmf <digits 0-9 A-D * #> [on_frames] [gap_frames]\n"
              "  counts are FRAMES, parsed HEX like every other argument (d2 = 2 decimal).\n"
              "  one CHAN_D frame is the 60 ms TDMA slot, so the default on=2/gap=1 is ~120/60 ms aired.\n"
              "  REFUSED unless a call is already keyed — this never keys the PA itself.\n");
        return;
    }

    const char *s = argv[1];
    unsigned n = 0;
    while (s[n]) n++;
    if (n == 0 || n > DTMF_MAX) {
        puts_("dtmf: 1.."); putdec(DTMF_MAX); puts_(" digits\n"); return;
    }
    /* Validate the whole string before airing any of it. Half a sequence is worse than none: a repeater that has
     * received "12" of "12#" is in a state nobody intended and nobody can see. Rejecting up front is also the only
     * way a typo is reported as a typo. */
    for (unsigned i = 0; i < n; i++) {
        if (dtmf_idx(s[i]) == 0xFFu) {
            puts_("dtmf: '"); putc_(s[i]); puts_("' is not a DTMF key (0-9 A-D * #) — nothing sent\n");
            return;
        }
    }

    uint16_t on_fr = DTMF_ON_DEF, gap_fr = DTMF_GAP_DEF;
    if (argc > 2) { int ok = 1; uint32_t v = parse_num(argv[2], &ok);
                    if (!ok || v == 0 || v > DTMF_FRAMES_MAX) { puts_("dtmf: on_frames 0x01..0x10 (args are HEX; d10 = 10 decimal)\n"); return; }
                    on_fr = (uint16_t)v; }
    if (argc > 3) { int ok = 1; uint32_t v = parse_num(argv[3], &ok);
                    if (!ok || v > DTMF_FRAMES_MAX) { puts_("dtmf: gap_frames 0x00..0x10 (args are HEX; d10 = 10 decimal)\n"); return; }
                    gap_fr = (uint16_t)v; }

    if (!g_tx_active) {
        puts_("dtmf: REFUSED — no call is keyed. This sends into a LIVE over and never keys the PA\n"
              "      itself; key a call first (dummy load, per the charter).\n");
        return;
    }

    unsigned done = 0;
    for (unsigned i = 0; i < n; i++) {
        if (!dtmf_send_one(dtmf_idx(s[i]), on_fr, gap_fr)) break;
        done++;
        if (io_abort_requested()) break;
    }
    puts_("dtmf: "); putdec(done); puts_(" of "); putdec(n); puts_(" digits aired, ");
    putdec((uint32_t)on_fr); puts_(" on / "); putdec((uint32_t)gap_fr); puts_(" gap frames");
    if (done < n) puts_("  — CUT SHORT (abort, SCT NAK, or a starved CHAN_D; see `fault`)");
    putc_('\n');
}

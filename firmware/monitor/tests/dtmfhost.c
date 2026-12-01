/* dtmfhost — host self-check of dtmf.inc.c (DTMF over DMR). No hardware.
 *
 * What is worth testing here is not "does it beep" — no host can answer that. What is testable, and is where the cost of
 * a mistake lands, is the wire bytes and the failure paths:
 *
 *   · the digit -> index map, against the stock firmware's own. A wrong map is a radio that dials the wrong number, or
 *     sends a repeater a control code the operator never typed — silently, and correctly as far as every other check is
 *     concerned.
 *   · that a bad character is rejected rather than folded to '#'. The stock fallback is 15; ours must not be, because the
 *     stock firmware maps a physical keypad (where the fallback is unreachable) and this maps a typed string (where it
 *     is one slip away).
 *   · that the tone is always gated off. A tone left on is not a missing digit — it is a radio transmitting a continuous
 *     tone until something else clears it. Every early exit is driven here: SCT NAK on the on-edge, a starved CHAN_D,
 *     and an operator abort.
 *   · that nothing airs until the whole string validates. Half a sequence puts a repeater in a state the operator did
 *     not ask for and cannot see.
 *   · that it refuses when no call is keyed, so the command can never key the PA.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* ---------------- the console shims dtmf.inc.c prints through (captured, so usage text is testable) */
static char g_out[4096]; static unsigned g_out_n;
static void putc_(char c){ if(g_out_n + 1 < sizeof g_out) g_out[g_out_n++] = c; g_out[g_out_n] = 0; }
static void puts_(const char *s){ while(*s) putc_(*s++); }
static void putdec(uint32_t v){ char b[12]; int i=0; if(!v) putc_('0');
                                while(v){ b[i++] = (char)('0' + v % 10u); v /= 10u; }
                                while(i) putc_(b[--i]); }
static void out_reset(void){ g_out_n = 0; g_out[0] = 0; }
static int  said(const char *s){ return strstr(g_out, s) != NULL; }

/* the shipped parser (monparse.h), not a copy: a shim (non-sticky, refusing `0x`, no overflow check) would hide a
 * regression in mp_parse_num. */
#include "monparse.h"
static uint32_t parse_num(const char *s, int *ok) { return mp_parse_num(s, ok); }

/* ---------------- the two things dtmf.inc.c drives, instrumented ---------------- */
#define WIRE_N 64
static struct { uint8_t idx; int on; } g_wire[WIRE_N];
static unsigned g_wire_n;
static int g_nak_on = 0;                 /* make the ON edge fail */
static int g_nak_off = 0;                /* make the OFF edge fail */
static int sct_vocoder_dtmf(uint8_t idx, int on)
{
    if(g_wire_n < WIRE_N){ g_wire[g_wire_n].idx = idx; g_wire[g_wire_n].on = on; g_wire_n++; }
    return on ? !g_nak_on : !g_nak_off;
}
static int g_pump_cap = 1000;            /* frames the "SCT" will still give us */
static int g_pump_total;
static int g_abort = 0;
static int io_abort_requested(void){ return g_abort; }
/* This mirrors the real dmr_tx_pump (mode_dmr.inc.c), including its abort check. A plain counter would make the abort
 * test measure the stub ("1 of 4 digits aired" — a number the firmware cannot produce, because the real pump breaks on
 * the abort and hands back 0). A stub that is easier than the thing it replaces makes the test pass under behaviour
 * that does not exist. */
static int dmr_tx_pump(int frames)
{
    int got = 0;
    for(int i = 0; i < frames; i++){
        if(io_abort_requested()) break;
        if(g_pump_cap <= 0) break;
        g_pump_cap--; got++;
    }
    g_pump_total += got;
    return got;
}
static volatile uint8_t g_tx_active = 0;

#include "dtmf.inc.c"

static void scen_reset(void)
{
    g_wire_n = 0; g_nak_on = g_nak_off = 0; g_pump_cap = 1000; g_pump_total = 0;
    g_abort = 0; g_tx_active = 1;
    g_dtmf_sent = g_dtmf_nak = g_dtmf_short = 0;
    out_reset();
}
static void run(int argc, const char *a0, const char *a1, const char *a2, const char *a3)
{
    char *v[4]; v[0] = (char*)a0; v[1] = (char*)a1; v[2] = (char*)a2; v[3] = (char*)a3;
    cmd_dtmf(argc, v);
}

int main(void)
{
    printf("dtmfhost — #118 DTMF over DMR: the map, the bytes, and every way out\n\n");

    printf("THE MAP — stock's index order (D878 vocoder_tone_play @0x08069ad0):\n");
    { int allok = 1;
      const char *digits = "0123456789";
      for(int i = 0; i < 10; i++) if(dtmf_idx(digits[i]) != (uint8_t)i) allok = 0;
      ck(allok, "'0'..'9' -> 0..9   (stock: key id <=10 -> id-1)");
      ck(dtmf_idx('A') == 10 && dtmf_idx('B') == 11, "'A','B' -> 10,11   (stock: key 19/20)");
      ck(dtmf_idx('C') == 12 && dtmf_idx('D') == 13, "'C','D' -> 12,13   (stock: key 15/16)");
      ck(dtmf_idx('*') == 14, "'*' -> 14   (stock: key 11)");
      ck(dtmf_idx('#') == 15, "'#' -> 15   (stock: key 12)");
      ck(dtmf_idx('a') == 10 && dtmf_idx('d') == 13, "lower case a..d accepted, same indices");
      /* the one that matters most: the stock firmware folds an unknown key to 15 ('#'). This must not — the stock
       * firmware maps a keypad, where the fallback is unreachable; this maps typed text. */
      ck(dtmf_idx('E') == 0xFF && dtmf_idx('X') == 0xFF && dtmf_idx(' ') == 0xFF && dtmf_idx('+') == 0xFF,
         "a NON-DTMF character is 0xFF (rejected), NOT stock's '#' fallback");
      /* Table 1-13's range must be exactly 16 codes: no index may escape the 0x80..0x8F window. */
      int esc = 0;
      for(int c = 0; c < 128; c++){ uint8_t ix = dtmf_idx((char)c); if(ix != 0xFF && ix > 15) esc = 1; }
      ck(!esc, "no character maps outside Table 1-13's 16 DTMF codes"); }

    printf("\nTHE WIRE — what one digit puts on the bus:\n");
    { scen_reset();
      run(2, "dtmf", "A", 0, 0);
      ck(g_wire_n == 2, "one digit = exactly TWO field writes (gate on, gate off)");
      ck(g_wire[0].on == 1 && g_wire[0].idx == 10, "the ON edge carries index 10 for 'A'");
      ck(g_wire[1].on == 0, "the OFF edge follows it");
      ck(g_pump_total == (int)(DTMF_ON_DEF + DTMF_GAP_DEF),
         "the default digit airs on-frames THEN gap-frames"); }

    printf("\nA STRING — order preserved, one on/off pair each:\n");
    { scen_reset();
      run(2, "dtmf", "1*3#", 0, 0);
      ck(g_wire_n == 8, "4 digits -> 8 field writes");
      ck(g_wire[0].idx == 1 && g_wire[2].idx == 14 && g_wire[4].idx == 3 && g_wire[6].idx == 15,
         "'1','*','3','#' air in order as 1,14,3,15");
      ck(g_dtmf_sent == 4, "all four counted as sent");
      ck(said("4 of 4 digits aired"), "the report says what actually aired"); }

    printf("\n★ THE OFF EDGE IS UNCONDITIONAL — a tone left gated on is a radio stuck transmitting:\n");
    { scen_reset(); g_nak_on = 1;
      run(2, "dtmf", "5", 0, 0);
      ck(g_wire_n == 2 && g_wire[1].on == 0, "the SCT NAKs the ON edge -> the OFF edge STILL goes out");
      ck(g_dtmf_nak == 1 && g_dtmf_sent == 0, "counted as a NAK, not as a digit sent");
      ck(said("CUT SHORT"), "and the operator is told it was cut short"); }
    { scen_reset(); g_pump_cap = 1;                    /* the SCT starves us mid-digit */
      run(2, "dtmf", "5", 0, 0);
      ck(g_wire_n == 2 && g_wire[1].on == 0, "CHAN_D starves mid-digit -> the OFF edge STILL goes out");
      ck(g_dtmf_short == 1 && g_dtmf_sent == 0, "counted as SHORT: the digit was aired for less than asked"); }
    { scen_reset(); g_abort = 1;                       /* operator hits the stop key */
      run(2, "dtmf", "1234", 0, 0);
      /* the real pump breaks on the abort and returns 0 frames, so the first digit is already cut short — the string
       * stops there and, critically, the tone is gated off on the way out. */
      ck(g_wire_n == 2 && g_wire[1].on == 0, "an abort stops the string, tone gated OFF");
      ck(said("0 of 4 digits aired"), "no digit is claimed as sent when none aired in full");
      ck(g_dtmf_short == 1 && g_dtmf_sent == 0, "the aborted digit counts as SHORT, not as sent"); }

    printf("\nVALIDATE BEFORE AIRING — half a sequence is worse than none:\n");
    { scen_reset();
      run(2, "dtmf", "12X4", 0, 0);
      ck(g_wire_n == 0 && g_pump_total == 0, "one bad character -> NOTHING is transmitted");
      ck(said("'X' is not a DTMF key"), "and the report names the offending character"); }
    { scen_reset();
      run(2, "dtmf", "123456789012345678901234567890123", 0, 0);   /* 33 digits, cap is 32 */
      ck(g_wire_n == 0, "a string past the cap airs nothing");
      ck(said("digits"), "the cap is reported as a digit-count limit"); }

    printf("\n★ IT NEVER KEYS THE PA — the safety property, not a convenience:\n");
    { scen_reset(); g_tx_active = 0;
      run(2, "dtmf", "1", 0, 0);
      ck(g_wire_n == 0 && g_pump_total == 0, "no call keyed -> nothing is sent to the SCT at all");
      ck(said("REFUSED"), "and it says REFUSED rather than failing quietly"); }
    { /* the check must be able to fail: prove the same string does air when a call is up, or the test above passes for
       * any reason at all. */
      scen_reset();
      run(2, "dtmf", "1", 0, 0);
      ck(g_wire_n == 2, "positive control: with a call keyed, the same string DOES air"); }

    printf("\nARGUMENTS — frames, parsed HEX like every other monitor argument:\n");
    { scen_reset();
      run(4, "dtmf", "1", "d3", "d2");
      ck(g_pump_total == 5, "on=d3 gap=d2 airs 5 frames (decimal, via the d prefix)"); }
    { scen_reset();
      run(4, "dtmf", "1", "10", "0");
      /* 0x10 = 16, and 16 is the cap: a value where hex and decimal differ, so this proves the base rather than
       * coinciding under both. Decimal-10 parsing would air 10 frames, not 16. */
      ck(g_pump_total == 16, "on='10' is HEX 0x10 = 16 frames, not decimal ten"); }
    { scen_reset();
      run(3, "dtmf", "1", "11", 0);          /* 0x11 = 17, one past the cap */
      ck(g_wire_n == 0, "one frame past the cap is refused, nothing aired");
      ck(said("0x01..0x10"), "and the usage states the base explicitly"); }
    { scen_reset();
      run(4, "dtmf", "1", "1", "0");
      ck(g_pump_total == 1, "gap=0 is legal: one frame on, no pause"); }

    printf("\nTHE CENSUS — `dtmf` with no digits reports and sends nothing:\n");
    { scen_reset();
      run(2, "dtmf", "12", 0, 0);
      out_reset();
      run(1, "dtmf", 0, 0, 0);
      ck(g_wire_n == 4, "the bare command airs nothing of its own");
      ck(said("sent=2"), "it reports the digits sent since boot");
      ck(said("naks=0") && said("short=0"), "...and both failure counters"); }

    printf("\n%s\n", fails ? "DTMFHOST: SOME CHECKS FAILED" : "dtmfhost: all checks passed");
    return fails ? 1 : 0;
}

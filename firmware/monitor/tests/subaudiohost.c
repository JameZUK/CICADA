/* subaudiohost — host self-check of subaudio.h (FM sub-audio: CTCSS / DCS): the DCS word against two independent oracles,
 * the value encoding and its labels, and every stock detector rule on its firing and non-firing side. Mutants (Makefile
 * SUBAUDIO_MUTS) each make it fail. The tables' bytes are checked against the stock image by check_analog_stock.py. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#ifndef SUBAUDIO_SRC
#define SUBAUDIO_SRC "subaudio.h"
#endif
#include SUBAUDIO_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } }while(0)

static uint32_t pmod(uint32_t a, uint32_t g){               /* polynomial remainder over GF(2) */
    int gl = 0; for(uint32_t t = g; t; t >>= 1) gl++;
    for(;;){ int al = 0; for(uint32_t t = a; t; t >>= 1) al++; if(al < gl) return a; a ^= g << (al - gl); }
}
static int run(sa_det *d, uint16_t r, int n, int (*step)(sa_det *, uint16_t)){ for(int i = 0; i < n; i++) step(d, r); return d->match; }
static int st_ctc(sa_det *d, uint16_t r){ sa_step_ctc(d, r); return 0; }
static int st_dcsn(sa_det *d, uint16_t r){ sa_step_dcs(d, r, 0); return 0; }
static int st_dcsi(sa_det *d, uint16_t r){ sa_step_dcs(d, r, 1); return 0; }

int main(void){
    char b[8];
    /* ── the DCS word: oracle 1 = the AT1846S programming guide's worked example (UNreversed), oracle 2 = Golay(23,12) ── */
    CK(sa_dcs_golay(023) == 0x763813u, "D023 word = the guide's 4bH=0x76 4cH=0x3813 (got 0x%06x)", (unsigned)sa_dcs_golay(023));
    CK(sa_dcs_reg(023) == 0x640e37u, "D023 register = stock's 23-bit reversal 0x64/0x0e37 (got 0x%06x)", (unsigned)sa_dcs_reg(023));
    for(uint16_t c = 0; c < 512u; c++){
        uint32_t w = sa_dcs_golay(c), r = sa_dcs_reg(c), back = 0u, t = r;
        if(pmod(w, 0xC75u)){ CK(0, "code %03o: word not a Golay(23,12) codeword (g=0xC75)", c); break; }
        if(pmod(r, 0xAE3u)){ CK(0, "code %03o: reversed word not divisible by the reciprocal 0xAE3", c); break; }
        for(int i = 0; i < 23; i++){ back = (back << 1) | (t & 1u); t >>= 1; }
        if(back != w || (w & 0xFFFu) != (0x800u | c) || (w >> 23)){ CK(0, "code %03o: word layout wrong", c); break; }
    }
    /* ── the tables ── */
    for(unsigned i = 0; i < SA_CTC_N; i++){
        CK(SA_CTC_DET[i] >= SA_CTC_NOM[i] && SA_CTC_DET[i] <= SA_CTC_NOM[i] + 14u, "det[%u] within +1.4 Hz of nominal", i);
        if(i) CK(SA_CTC_NOM[i] > SA_CTC_NOM[i-1], "nominal list strictly increasing at %u", i);
    }
    CK(SA_CTC_NOM[1] == 670u && SA_CTC_NOM[13] == 1000u && SA_CTC_NOM[50] == 2541u, "EIA anchors 67.0 / 100.0 / 254.1");
    /* ── the value encoding + labels + parse ── */
    CK(sa_type(0) == SA_T_OFF && sa_type(1) == SA_T_CTC && sa_type(51) == SA_T_CTC && sa_type(52) == SA_T_DCS
       && sa_type(1075) == SA_T_DCS && sa_type(1076) == SA_T_OFF, "type boundaries");
    CK(!strcmp(sa_label(b, 0), "Off"), "label off: %s", b);
    CK(!strcmp(sa_label(b, SA_CTC0 + 1), "67.0"), "label 67.0: %s", b);
    CK(!strcmp(sa_label(b, SA_CTC0 + 0), "62.5"), "label 62.5: %s", b);
    CK(!strcmp(sa_label(b, SA_CTC0 + 13), "100.0"), "label 100.0: %s", b);
    CK(!strcmp(sa_label(b, SA_DCSN0 + 023), "D023N"), "label D023N: %s", b);
    CK(!strcmp(sa_label(b, SA_DCSI0 + 0754), "D754I"), "label D754I: %s", b);
    CK(sa_dcs_code(SA_DCSI0 + 0754) == 0754 && sa_dcs_inv(SA_DCSI0 + 0754) && !sa_dcs_inv(SA_DCSN0 + 0754), "dcs fields");
    for(uint16_t v = 0; v <= SA_MAX; v++){
        int32_t p = sa_parse(sa_label(b, v));
        if(p != (int32_t)v){ CK(0, "parse(label(%u)) = %d", v, (int)p); break; }
    }
    CK(sa_parse("D023") == -1 && sa_parse("D08N") == -1 && sa_parse("D089N") == -1 && sa_parse("67") == -1
       && sa_parse("67.1") == -1 && sa_parse("") == -1 && sa_parse("d754i") == (int32_t)(SA_DCSI0 + 0754)
       && sa_parse("OFF") == 0, "parse refusals + case");
    CK(sa_valid(SA_MAX) == SA_MAX && sa_valid(SA_MAX + 1u) == SA_OFF, "valid");

    /* ── the stock CTCSS detector: 5 hits set, 15 misses clear, a hit restarts the clear count; bit 9 only ── */
    sa_det d; sa_det_reset(&d);
    CK(!run(&d, 0x0200u, 4, st_ctc) && run(&d, 0x0200u, 1, st_ctc), "ctc: set on the 5th hit, not the 4th");
    CK(run(&d, 0x0000u, 14, st_ctc) && !run(&d, 0x0000u, 1, st_ctc), "ctc: clear on the 15th miss, not the 14th");
    sa_det_reset(&d); run(&d, 0x0200u, 5, st_ctc); run(&d, 0, 10, st_ctc); run(&d, 0x0200u, 1, st_ctc);
    CK(run(&d, 0, 14, st_ctc), "ctc: a hit restarts the clear count");
    sa_det_reset(&d); CK(!run(&d, 0x01C0u | 0x0020u, 20, st_ctc), "ctc: bits 8/7/6/5 never match CTCSS");
    sa_det_reset(&d); d.ste = 1u; run(&d, 0x0200u, 5, st_ctc); CK(d.match && !d.ste, "ctc: matching clears the tail flag");
    /* ── the stock DCS detector: bit 7 normal / bit 6 inverted, 5 to set, 90 to clear ── */
    sa_det_reset(&d); CK(!run(&d, 0x0080u, 4, st_dcsn) && run(&d, 0x0080u, 1, st_dcsn), "dcs N: 5th hit sets");
    CK(run(&d, 0, 89, st_dcsn) && !run(&d, 0, 1, st_dcsn), "dcs N: 90th miss clears, not the 89th");
    sa_det_reset(&d); CK(!run(&d, 0x0040u, 20, st_dcsn), "dcs N: the inverted bit never matches a normal code");
    sa_det_reset(&d); CK(run(&d, 0x0040u, 5, st_dcsi), "dcs I: bit 6 sets");
    sa_det_reset(&d); CK(!run(&d, 0x0080u, 20, st_dcsi), "dcs I: the normal bit never matches an inverted code");
    /* ── the stock squelch-tail detector: 7 to set (a miss restarts at 1), 15 to clear; CTCSS + CTC Ste < 2 = never ── */
    sa_det_reset(&d); for(int i = 0; i < 6; i++) sa_step_ste(&d, 0x0100u, 0, 0); CK(!d.ste, "ste: not on the 6th");
    sa_step_ste(&d, 0x0100u, 0, 0); CK(d.ste, "ste: set on the 7th");
    for(int i = 0; i < 14; i++) sa_step_ste(&d, 0, 0, 0);
    CK(d.ste, "ste: held through 14 misses");
    sa_step_ste(&d, 0, 0, 0); CK(!d.ste, "ste: cleared on the 15th miss");
    sa_det_reset(&d); for(int i = 0; i < 3; i++) sa_step_ste(&d, 0x0100u, 0, 0); sa_step_ste(&d, 0, 0, 0);
    for(int i = 0; i < 5; i++) sa_step_ste(&d, 0x0100u, 0, 0);
    CK(!d.ste, "ste: a miss restarts at 1 (6 more needed)");
    sa_step_ste(&d, 0x0100u, 0, 0); CK(d.ste, "ste: ...and the 6th after the miss sets it");
    sa_det_reset(&d); d.n = 3u; for(int i = 0; i < 7; i++) sa_step_ste(&d, 0x0100u, 0, 0); CK(d.ste && d.n == 0u, "ste: setting clears the tone counter");
    sa_det_reset(&d); d.ste = 1u; sa_step_ste(&d, 0x0100u, 1, 0); CK(!d.ste, "ste: CTCSS channel + CTC Ste 0 forces it off");
    sa_det_reset(&d); for(int i = 0; i < 10; i++) sa_step_ste(&d, 0x0100u, 1, 2); CK(!d.ste, "ste: CTCSS + phase mode needs bit 5");
    sa_det_reset(&d); for(int i = 0; i < 7; i++) sa_step_ste(&d, 0x0120u, 1, 2); CK(d.ste, "ste: CTCSS + phase mode: bits 8+5 set it");
    /* ── sa_poll: the call rule and the tail's effect on the match ── */
    sa_det_reset(&d); for(int i = 0; i < 10; i++) sa_poll(&d, 0x0200u, SA_T_CTC, 0, 0, 1, 0, 1);
    CK(!d.match, "poll: carrier squelch never runs the tone detector");
    sa_det_reset(&d); for(int i = 0; i < 5; i++) sa_poll(&d, 0x0200u, SA_T_CTC, 0, 1, 0, 0, 1);
    CK(d.match, "poll: CTC/DCS squelch runs the CTCSS detector");
    sa_det_reset(&d); for(int i = 0; i < 5; i++) sa_poll(&d, 0x0080u, SA_T_DCS, 0, 1, 0, 0, 1);
    CK(d.match, "poll: ... and the DCS detector on a DCS channel");
    for(int i = 0; i < 7; i++) sa_poll(&d, 0x0180u, SA_T_DCS, 0, 1, 0, 0, 1);
    CK(d.ste && !d.match, "poll: DCS turn-off tone (bit 8) detected -> match dropped");
    sa_det_reset(&d); for(int i = 0; i < 10; i++) sa_poll(&d, 0x0100u, SA_T_OFF, 0, 0, 1, 0, 0);
    CK(!d.ste, "poll: an UNARMED tail detector stays clear (#337 E8)");
    sa_det_reset(&d); for(int i = 0; i < 7; i++) sa_poll(&d, 0x0100u, SA_T_OFF, 0, 0, 1, 0, 1);
    CK(d.ste, "poll: an armed one detects (No-Signal Ste on, carrier squelch)");
    sa_det_reset(&d); for(int i = 0; i < 7; i++) sa_poll(&d, 0x0100u, SA_T_OFF, 0, 0, 0, 0, 1);
    CK(!d.ste, "poll: No-Signal Ste off + carrier squelch never runs the tail detector");
    /* ── the stock speaker rule ── */
    sa_det_reset(&d);
    CK(!sa_audio_open(&d, 0, 0) && sa_audio_open(&d, 1, 0) && !sa_audio_open(&d, 1, 1), "audio: carrier open / tone closed unmatched");
    d.match = 1u; CK(sa_audio_open(&d, 1, 1) && !sa_audio_open(&d, 0, 1), "audio: tone opens only when matched AND squelch open");
    d.ste = 1u; CK(!sa_audio_open(&d, 1, 0), "audio: carrier squelch mutes on the tail");

    if(fails){ printf("subaudiohost: %d FAIL\n", fails); return 1; }
    printf("subaudiohost: OK\n");
    return 0;
}

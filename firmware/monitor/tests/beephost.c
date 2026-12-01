/* beephost.c — host test of beep_synth.inc.c, the SID-style sample generator behind every UI tone. `make` runs it on the
 * real unit and then on sed-made mutants (one per way it can go wrong), each of which must fail — see the beephost target.
 * BEEP_SRC lets the Makefile substitute a mutant copy of the unit. */
#include <stdint.h>
#include <stdio.h>
#ifndef BEEP_SRC
#define BEEP_SRC "beep_synth.inc.c"
#endif
#include BEEP_SRC

static int fails = 0;
#define CK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

/* Run a tune to completion; returns the number of samples produced before done, and fills stats. */
typedef struct { uint32_t n, nonzero, maxv; uint32_t distinct_inc; } run_t;
static run_t run(const tone_step_t *seq, uint8_t n, uint8_t amp, uint32_t limit)
{
    beep_state_t s; run_t r = {0, 0, 0, 0};
    uint32_t seen[8] = {0}; int ns = 0;
    beep_synth_start(&s, seq, n, amp);
    while (!s.done && r.n < limit) {
        uint8_t v = beep_synth_tick(&s);
        if (s.done) break;
        r.n++;
        if (v) r.nonzero++;
        if (v > r.maxv) r.maxv = v;
        uint32_t inc = s.inc[s.ai]; int found = 0;
        for (int k = 0; k < ns; k++) if (seen[k] == inc) found = 1;
        if (!found && ns < 8) seen[ns++] = inc;
    }
    r.distinct_inc = (uint32_t)ns;
    return r;
}

int main(void)
{
    /* 1. exact length: a tune lasts exactly sum(ms) * FS/1000 samples, then is done */
    static const tone_step_t t1[] = { { N_C6, 10, BEEP_V_PURE }, { TONE_REST, 5, BEEP_V_PURE }, { N_G6, 10, BEEP_V_MAJ } };
    run_t r = run(t1, 3, 90, 100000);
    CK(r.n == 25u * (BEEP_FS / 1000u), "a tune must last exactly the sum of its steps, then end");

    /* 2. a rest is silent */
    static const tone_step_t t2[] = { { TONE_REST, 20, BEEP_V_LEAD } };
    r = run(t2, 1, 90, 100000);
    CK(r.n == 20u * (BEEP_FS / 1000u) && r.nonzero == 0, "a REST must output zero for its whole length");

    /* 3. amplitude never exceeds amp (stock's peak law) */
    static const tone_step_t t3[] = { { N_A6, 30, BEEP_V_PURE }, { N_A6, 30, BEEP_V_NOISE }, { N_A6, 30, BEEP_V_TRI } };
    r = run(t3, 3, 45, 100000);
    CK(r.maxv <= 45u && r.maxv >= 40u, "output must reach but never exceed the amplitude (the volume law)");
    CK(beep_amp_for_level(15) == 90u && beep_amp_for_level(0) == 5u, "stock's law: peak = (180>>1)*(level+1)>>4");

    /* 4. pulse width: the 12.5 % blip is high ~1/8 of the time */
    static const tone_step_t t4[] = { { N_C6, 100, BEEP_V_BLIP } };
    r = run(t4, 1, 90, 100000);
    CK(r.nonzero * 100u / r.n >= 9u && r.nonzero * 100u / r.n <= 16u, "a 12.5 % pulse must be high ~12.5 % of samples");

    /* 5. arpeggio: a chord voice cycles three pitches; a plain voice holds one */
    static const tone_step_t t5[] = { { N_C6, 100, BEEP_V_MAJ } };
    r = run(t5, 1, 90, 100000);
    CK(r.distinct_inc == 3u, "a chord arpeggio must cycle 3 distinct pitches");
    static const tone_step_t t6[] = { { N_C6, 100, BEEP_V_PURE } };
    r = run(t6, 1, 90, 100000);
    CK(r.distinct_inc == 1u, "a plain voice must hold one pitch");

    /* 6. pitch: C6 (1047 Hz) completes ~105 cycles in 100 ms (count rising edges of the square) */
    {
        beep_state_t s; beep_synth_start(&s, t6, 1, 90);
        uint32_t edges = 0; uint8_t prev = 0;
        for (int i = 0; i < 2000; i++) { uint8_t v = beep_synth_tick(&s); if (v && !prev) edges++; prev = v; }
        CK(edges >= 102u && edges <= 107u, "a note must sound at its frequency (C6 = 1047 Hz)");
    }

    /* 7. an empty tune is done at once and silent */
    r = run(t1, 0, 90, 100000);
    CK(r.n == 0u, "an empty tune must be done immediately");

    /* 8. padding: a lead-in and a tail are silent and extend the tune by exactly their length (stock's settle rest) */
    {
        beep_state_t s; uint32_t n = 0, loud_in_pad = 0;
        beep_synth_start(&s, t6, 1, 90); beep_synth_pad(&s, 30, 10);
        while (!s.done && n < 100000) {
            uint8_t v = beep_synth_tick(&s); if (s.done) break;
            if (v && (n < 30u * (BEEP_FS / 1000u) || n >= 130u * (BEEP_FS / 1000u))) loud_in_pad++;
            n++;
        }
        CK(n == 140u * (BEEP_FS / 1000u), "a padded tune must last lead + body + tail exactly");
        CK(loud_in_pad == 0, "the lead-in and the tail must be silent");
    }

    /* 9. the Hy-Gain voices: pitch STARTS at the measured Hz (detune) and GLIDES up to the measured end Hz */
    {
        static const tone_step_t hg[] = { { N_E7, 165, BEEP_V_HG_PEE }, { N_E7, 95, BEEP_V_HG_WITT } };
        beep_state_t s; beep_synth_start(&s, hg, 2, 90);
        uint32_t i0 = s.inc[0], i1 = 0, w0 = 0, w1 = 0, n = 0;
        while (!s.done && n < 100000) {
            beep_synth_tick(&s); n++;
            if (n == 165u * (BEEP_FS / 1000u) - 1u) i1 = s.inc[0];
            if (n == 165u * (BEEP_FS / 1000u) + 1u) w0 = s.inc[0];
            if (n == 260u * (BEEP_FS / 1000u) - 1u) w1 = s.inc[0];
        }
        double hz0 = (double)i0 * BEEP_FS / 4294967296.0, hz1 = (double)i1 * BEEP_FS / 4294967296.0;
        double hw0 = (double)w0 * BEEP_FS / 4294967296.0, hw1 = (double)w1 * BEEP_FS / 4294967296.0;
        CK(hz0 > 2690 && hz0 < 2710, "Hy-Gain 'pee' must start at 2700 Hz (measured)");
        CK(hz1 > 2810 && hz1 < 2840, "Hy-Gain 'pee' must glide up to ~2825 Hz in 165 ms (measured)");
        CK(hw0 > 2655 && hw0 < 2675, "Hy-Gain 'witt' must restart at 2665 Hz (measured)");
        CK(hw1 > 2712 && hw1 < 2738, "Hy-Gain 'witt' must glide up to ~2725 Hz in 95 ms (measured)");
        static const tone_step_t sn[] = { { N_A5, 50, BEEP_V_HG_PEE } };
        r = run(sn, 1, 90, 100000);
        CK(r.maxv >= 85u && r.nonzero * 100u / r.n >= 80u, "the sine voice must reach full amplitude and be non-zero most of the cycle");
    }

    if (fails) { printf("beephost: %d FAIL\n", fails); return 1; }
    printf("beephost: OK\n");
    return 0;
}

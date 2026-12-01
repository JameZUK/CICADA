/* beep_synth.inc.c — the beep synth: one sample per call, pure (no MMIO), host-tested by beephost.c.
 *
 * The sample generator behind every UI tone (key click, roger, boot, notify, error). beep.inc.c calls
 * beep_synth_tick() from the TIMER4 interrupt at BEEP_FS and writes the result into TIMER3 CH3 — stock's own tone
 * hardware (PWM on PB9, see beep.inc.c). This file only decides what the next sample is. beep_synth_start() and
 * beep_synth_pad() are called by beep_play with the interrupt masked.
 *
 * Stock vs CICADA — a deliberate deviation (R-R2): a Commodore 64 chip-tune / keygen sound, to suit the firmware's
 * theme.
 *   Stock (D878): one fixed voice — a 32-entry raised-cosine table (0..180..0), the ISR rate set per note to
 *   16 x Hz (TIMER4 PSC 9, ARR = 750000/Hz - 1) and the index stepped by 2, so one table cycle = one note period.
 *   CICADA: a fixed sample rate with a 32-bit phase accumulator, so a note can change pitch inside the interrupt —
 *   which is what a SID-style voice needs: fast arpeggios (the C64 "chord" trick, a new pitch every ~20 ms),
 *   pulse-width sweep, and SID's four waveforms (pulse, triangle, saw, noise). The tune is also stepped here,
 *   sample-accurately, because a main-loop poll can be ~140 ms late — far too coarse for 20 ms arpeggio steps.
 *   Kept from stock: the timers, pin, carrier, gate and the amplitude law — peak = (180 >> 1) * (level + 1) >> 4,
 *   level = the volume knob. So a tone is never louder than stock's at the same knob position.
 *   Note: not ported: stock's quieter (>> 2) branch, selected by a flag whose meaning is not known yet.
 *   Way back: git (this unit + beep.inc.c are the whole engine).
 */
#include "tone_notes.h"

#define BEEP_FS 20000u                       /* sample rate, Hz — TIMER4 PSC 9 (12 MHz) / 600 */

/* A tune step. note = N_* index (tone_notes.h) or TONE_REST; ms = length; voice = BEEP_V_* below. */
typedef struct { uint8_t note; uint16_t ms; uint8_t voice; } tone_step_t;
#define TONE_REST 0xFFu

enum { BEEP_W_PULSE = 0, BEEP_W_TRI, BEEP_W_SAW, BEEP_W_NOISE, BEEP_W_SINE };

/* A voice = SID-style instrument. pw = pulse width (0..255 of the phase, PULSE only), pw_sweep = pw change per ms
 * (bounces between 16 and 240), arp = semitone offsets cycled every arp_ms (arp_n of them; 1 = no arpeggio). */
/* detune = 16.16 pitch multiplier applied to the note (0 = none: an off-grid pitch, e.g. a measured Hz); glide = upward
 * pitch slide, as a 2^-32 fraction of the current frequency added every ms (0 = none; single-pitch voices only). */
typedef struct { uint8_t wave, pw; int8_t pw_sweep; uint8_t arp_n, arp_ms; uint8_t arp[3]; uint32_t detune, glide; } beep_voice_t;
enum { BEEP_V_PURE = 0, BEEP_V_BLIP, BEEP_V_LEAD, BEEP_V_MAJ, BEEP_V_MIN, BEEP_V_TRI, BEEP_V_NOISE, BEEP_V_TRILL,
       BEEP_V_HG_PEE, BEEP_V_HG_WITT, BEEP_V_KLAXON, BEEP_V_COUNT };
static const beep_voice_t g_beep_voices[BEEP_V_COUNT] = {
    [BEEP_V_PURE]  = { BEEP_W_PULSE, 128,  0, 1,  0, {0, 0, 0} },   /* square — the plain console note       */
    [BEEP_V_BLIP]  = { BEEP_W_PULSE,  32,  0, 1,  0, {0, 0, 0} },   /* 12.5 % pulse — the thin SID "tik"      */
    [BEEP_V_LEAD]  = { BEEP_W_PULSE,  48,  3, 1,  0, {0, 0, 0} },   /* sweeping pulse — the keygen lead       */
    [BEEP_V_MAJ]   = { BEEP_W_PULSE, 128,  2, 3, 20, {0, 4, 7} },   /* major-chord arpeggio, 20 ms per note   */
    [BEEP_V_MIN]   = { BEEP_W_PULSE, 128,  2, 3, 20, {0, 3, 7} },   /* minor-chord arpeggio                   */
    [BEEP_V_TRI]   = { BEEP_W_TRI,     0,  0, 1,  0, {0, 0, 0} },   /* triangle — soft                         */
    [BEEP_V_NOISE] = { BEEP_W_NOISE,   0,  0, 1,  0, {0, 0, 0} },   /* noise — the SID drum                    */
    [BEEP_V_TRILL] = { BEEP_W_PULSE,  64,  0, 2, 30, {0, 6, 0} },   /* tritone trill — the "no"               */
    /* The Hy-Gain V "pee-witt" roger bleep, measured from recordings: two upward glides of a near-pure sine
     * (H3 -46 dB).
     *   "pee"  2700 -> 2825 Hz over ~165 ms;  step down;  "witt" 2665 -> 2725 Hz over ~95 ms.
     * Played on note E7 (2637 Hz): detune = start Hz / 2637 in 16.16; glide = ln(end/start)/ms x 2^32 per ms. */
    [BEEP_V_HG_PEE]  = { BEEP_W_SINE, 0, 0, 1, 0, {0, 0, 0}, 67102u, 1178034u },   /* 2700 -> 2825 Hz / 165 ms */
    /* the WarGames NORAD klaxon "whoop": a square wave gliding up one octave in 200 ms (ln2/200 x 2^32 per ms). */
    [BEEP_V_KLAXON]  = { BEEP_W_PULSE, 128, 0, 1, 0, {0, 0, 0}, 0u, 14885222u },
    [BEEP_V_HG_WITT] = { BEEP_W_SINE, 0, 0, 1, 0, {0, 0, 0}, 66232u, 1006576u },  /* 2665 -> 2725 Hz /  95 ms */
};

/* Stock's beep waveform, verbatim: its 32-entry raised-cosine table (0..180..0), used here for the SINE voice (scaled
 * to 0..255 at the output). */
static const uint8_t g_beep_sine[32] = { 0, 2, 7, 15, 26, 40, 55, 72, 90, 107, 125, 140, 154, 165, 173, 178,
                                         180, 178, 173, 165, 154, 140, 125, 107, 90, 72, 55, 40, 26, 15, 7, 2 };

/* 2^(k/12) in 16.16, k = 0..12 — the arpeggio pitch ratios (computed, not typed: python 65536*2**(k/12)). */
static const uint32_t g_beep_semi[13] = { 65536, 69433, 73562, 77936, 82570, 87480, 92682, 98193, 104032, 110218,
                                          116772, 123715, 131072 };

typedef struct {
    const tone_step_t *seq; uint8_t n, i;    /* the tune and the next step to load                     */
    uint32_t left;                           /* samples left in the current step                       */
    uint32_t phase, inc[3];                  /* DDS: phase accumulator + per-arp-slot increment         */
    uint8_t  an, ai; uint16_t arp_len, arp_left;
    uint8_t  wave, pw, rest; int8_t sweep; uint8_t ms_div; uint32_t glide;
    uint16_t lfsr; uint8_t nib, noise;
    uint8_t  amp;                            /* peak compare value (stock law, from the volume level)  */
    uint32_t lead, tail;                     /* silent samples before the first / after the last step (beep_synth_pad) */
    volatile uint8_t done;                   /* 1 = finished (or never started): output 0              */
} beep_state_t;

/* Load step s->i (advancing it). Returns 0 and sets done when the tune is over. */
static int beep_synth_load(beep_state_t *s)
{
    if (!s->seq || s->i >= s->n) { s->done = 1; return 0; }
    const tone_step_t *st = &s->seq[s->i++];
    const beep_voice_t *v = &g_beep_voices[st->voice < BEEP_V_COUNT ? st->voice : BEEP_V_PURE];
    s->left = (uint32_t)st->ms * (BEEP_FS / 1000u);
    s->rest = (uint8_t)(st->note == TONE_REST || st->note >= N_COUNT);
    s->wave = v->wave; s->pw = v->pw ? v->pw : 128u; s->sweep = v->pw_sweep; s->ms_div = 0;
    s->an = (uint8_t)((v->arp_n >= 1u && v->arp_n <= 3u) ? v->arp_n : 1u); s->ai = 0;
    s->arp_len = (uint16_t)(v->arp_ms * (BEEP_FS / 1000u)); s->arp_left = s->arp_len;
    uint32_t base = s->rest ? 0u : (uint32_t)(((uint64_t)g_tone_notes[st->note].hz << 32) / BEEP_FS);
    if (v->detune) base = (uint32_t)(((uint64_t)base * v->detune) >> 16);
    s->glide = (s->an == 1u) ? v->glide : 0u;
    for (int k = 0; k < 3; k++) {
        uint8_t semi = v->arp[k] <= 12u ? v->arp[k] : 0u;
        s->inc[k] = (uint32_t)(((uint64_t)base * g_beep_semi[semi]) >> 16);
    }
    return 1;
}

static void beep_synth_start(beep_state_t *s, const tone_step_t *seq, uint8_t n, uint8_t amp)
{
    s->seq = seq; s->n = n; s->i = 0; s->phase = 0; s->lfsr = 0xACE1u; s->nib = 0; s->noise = 0;
    s->amp = amp; s->done = 0; s->left = 0; s->lead = 0; s->tail = 0;
    if (!beep_synth_load(s)) s->done = 1;
}

/* Silence around a started tune: lead_ms before the first step, tail_ms after the last (beep.inc.c applies stock's). */
static void beep_synth_pad(beep_state_t *s, uint16_t lead_ms, uint16_t tail_ms)
{
    s->lead = (uint32_t)lead_ms * (BEEP_FS / 1000u);
    s->tail = (uint32_t)tail_ms * (BEEP_FS / 1000u);
}

/* One sample: the TIMER3 CH3 compare value, 0..amp. Called at BEEP_FS. */
static uint8_t beep_synth_tick(beep_state_t *s)
{
    if (s->done) return 0;
    if (s->lead) { s->lead--; return 0; }                           /* the lead-in: silence, speaker path settling */
    while (s->left == 0) {                                          /* a 0 ms step is skipped, not played */
        if (!beep_synth_load(s)) { if (s->tail) { s->tail--; s->done = 0; } return 0; }   /* then the tail */
    }
    s->left--;
    if (++s->ms_div >= (uint8_t)(BEEP_FS / 1000u)) {               /* once per ms: pulse-width sweep    */
        s->ms_div = 0;
        if (s->sweep) {
            int p = (int)s->pw + s->sweep;
            if (p > 240 || p < 16) { s->sweep = (int8_t)-s->sweep; p = (int)s->pw + s->sweep; }
            s->pw = (uint8_t)p;
        }
        if (s->glide) s->inc[0] += (uint32_t)(((uint64_t)s->inc[0] * s->glide) >> 32);   /* pitch slide */
    }
    if (s->an > 1u && s->arp_len && --s->arp_left == 0) {          /* arpeggio: next chord note          */
        s->arp_left = s->arp_len;
        if (++s->ai >= s->an) s->ai = 0;
    }
    if (s->rest) return 0;
    s->phase += s->inc[s->ai];
    uint8_t ph = (uint8_t)(s->phase >> 24), v;
    switch (s->wave) {
    case BEEP_W_TRI:   v = (uint8_t)(ph < 128u ? ph * 2u : (255u - ph) * 2u); break;
    case BEEP_W_SAW:   v = ph; break;
    case BEEP_W_NOISE: {                                            /* SID-style: clock the LFSR at 16 x f */
        uint8_t nb = (uint8_t)(s->phase >> 28);
        if (nb != s->nib) { s->nib = nb;
            s->lfsr = (uint16_t)((s->lfsr >> 1) ^ (-(s->lfsr & 1u) & 0xB400u)); s->noise = (uint8_t)s->lfsr; }
        v = s->noise; break; }
    case BEEP_W_SINE:  v = (uint8_t)(((uint32_t)g_beep_sine[ph >> 3] * 17u) / 12u); break;   /* 180 -> 255 */
    default:           v = (uint8_t)(ph < s->pw ? 255u : 0u); break;
    }
    return (uint8_t)(((uint32_t)v * s->amp) >> 8);
}

/* Stock's amplitude law: peak = (180 >> 1) * (level + 1) >> 4, level 0..15 = the volume knob. */
static uint8_t beep_amp_for_level(uint8_t level)
{
    if (level > 15u) level = 15u;
    return (uint8_t)(((180u >> 1) * (level + 1u)) >> 4);
}

/* tones.inc.c — the UI tone / bleep framework: a small non-blocking sequencer that plays short tunes (boot chime,
 * key click, notification, error, roger, low battery, busy, talk permit). Old-school 80s terminal bleeps.
 *
 * Interface: tone_key/notify/error/busy/permit/lowbatt/boot/roger() raise a request; tone_poll(), in the console
 * thread's idle loop, is the only thing that starts a tune; tone_busy_blocked() is the "radio busy" predicate other
 * units share; cmd_tone is the console. Requests never play inline (see "Request, don't play" below).
 *
 * Mechanism: stock's MCU tone hardware, via beep.inc.c (TIMER3 PWM on PB9, sampled by TIMER4), with a SID-style
 * voice from beep_synth.inc.c. Stock's key beep never goes through the SCT (a capture shows 0 field-0x1f writes
 * across audible key beeps): a tone sent as SCT LOCAL_TONE is accepted by the SCT and never heard. sct_local_tone()
 * survives as the `sct tone` facility; this file does not call it. The sequencer runs inside the sample interrupt
 * (sample-accurate steps, arpeggios); tone_service() only notices the end and restores the gates.
 *
 * Not the codec's beep generator: it exists only in DAC processing block PRB_P25 (AIC3204 DS Table 3), so every
 * note would write P0_R60 — a register the SCT also owns for voice, with no readback in any state (the SCT's 0x6A
 * codec read is a stub on V2.01.07BA). The MCU's own PWM needs neither.
 *
 * The "refused while a call is up" rule below is a policy, not a hardware constraint. It stays until an ear test
 * backs the change — lifting it is one predicate.
 *
 * Note: HPL is muted at idle by design (see mode_dmr.inc.c — the sidetone fix). A tune therefore unmutes the output
 * stage for its duration and re-mutes when it ends, through hw_unmute() / hw_mute() — never a raw codec poke, which
 * would ignore the volume setting (a bleep at full blast on a quietly-set radio), desync the engine's F_HPL shadow
 * and restore a hardcoded mute rather than the previous state.
 *
 * How loud is a tone? Exactly as loud as the volume knob says — never more. Stock's law: the PWM peak is
 * (180 >> 1) * (level + 1) >> 4 with level = the volume knob (beep_amp_for_level, beep_synth.inc.c). The level is
 * taken when the tune starts (hw_vol_level(g_vol_pct)), so a bleep follows the knob as set.
 */
#include "tone_notes.h"

/* tone_step_t {note, ms, voice} and TONE_REST live in beep_synth.inc.c (the ISR plays them). */

/* ---- the tunes. Short on purpose: a UI bleep that outstays its welcome is worse than silence. ----
 *
 * Style: Commodore 64 / keygen. SID voices from beep_synth.inc.c — thin pulse blips, a pulse-width-swept lead, fast
 * chord arpeggios (the C64 trick: one voice, a new chord note every 20 ms) and noise.
 *
 * Every pitched note is >= 620 Hz, deliberately. This is a small handheld transducer: below ~500 Hz is thin and
 * gutless, and the note carrying the message must be one the speaker can reproduce. (Arpeggios start at their root.)
 */
/* Power-up: "Cicada x WarGames", ~1.8 s.
 * WOPR-style computer blips -> a dark minor arpeggio run Am-F-G-E (E major = the harmonic-minor tension chord)
 * -> a noise hit -> a rising A-minor lead that resolves up ("shall we play a game?"). */
static const tone_step_t TUNE_BOOT[] = {
    { N_A6,   40, BEEP_V_BLIP }, { TONE_REST, 20, BEEP_V_PURE }, { N_E7, 40, BEEP_V_BLIP }, { TONE_REST, 20, BEEP_V_PURE },
    { N_C7,   40, BEEP_V_BLIP }, { TONE_REST, 20, BEEP_V_PURE }, { N_G7, 40, BEEP_V_BLIP }, { TONE_REST, 60, BEEP_V_PURE },
    { N_A5,  200, BEEP_V_MIN },  { N_F5,  200, BEEP_V_MAJ },     { N_G5, 200, BEEP_V_MAJ },  { N_E5, 200, BEEP_V_MAJ },
    { N_C6,   30, BEEP_V_NOISE },
    { N_A5,  120, BEEP_V_LEAD }, { N_C6,  120, BEEP_V_LEAD },    { N_E6, 120, BEEP_V_LEAD }, { N_A6, 350, BEEP_V_LEAD }
};
/* The key click: a short cicada bleat. Three tymbal pulses, each a thin high blip (A7, 12.5 % pulse) straight into a
 * noise rasp, with tiny gaps — ~50 ms of sound. Stock's 150 ms lead-in rest + 50 ms tail are added by beep_play
 * (beep.inc.c); that lead-in, not the length, is what makes a short sound audible (a 12 ms tik with no lead-in plays
 * and is not heard). Stock's own key beep is three rising 100 ms notes (1280/1540/1900 Hz). Way back: git. */
static const tone_step_t TUNE_KEY[] = {
    { N_A7, 6, BEEP_V_BLIP }, { N_C6, 7, BEEP_V_NOISE }, { TONE_REST, 4, BEEP_V_PURE },
    { N_A7, 6, BEEP_V_BLIP }, { N_C6, 7, BEEP_V_NOISE }, { TONE_REST, 4, BEEP_V_PURE },
    { N_G7, 6, BEEP_V_BLIP }, { N_C6, 9, BEEP_V_NOISE }
};
#define TONE_KEY_MAX_PCT 15u   /* the key click is never louder than the knob at 15 % */
static const tone_step_t TUNE_NOTIFY[] = {        /* a chord flick and a rising lead: "look at me" */
    { N_E6,   60, BEEP_V_MAJ }, { N_A6,  90, BEEP_V_LEAD }
};
/* Roger beep — "over": played into this radio's own speaker for both halves of the setting — whether it was my over
 * that ended or theirs. Nothing about a roger beep is transmitted; see the roger beep mode note below for why that is
 * the right answer and not a limitation. (A transmitted tone is possible: the SCT's VOCODER_TONE field 0x08 makes
 * the encoder emit a tone frame, see sct.inc.c — it is just not used for the roger beep.) */
/* the Hy-Gain V "pee-witt" — the two measured glides, see BEEP_V_HG_* in beep_synth.inc.c. */
static const tone_step_t TUNE_ROGER[] = {
    { N_E7, 165, BEEP_V_HG_PEE }, { N_E7, 95, BEEP_V_HG_WITT }
};
/* Low battery, WarGames-inspired: the NORAD DEFCON klaxon — three rising whoops (A4 -> A5 in 200 ms, square) — then
 * WOPR's computer chatter and a falling minor "game over". */
static const tone_step_t TUNE_LOWBATT[] = {
    { N_A4, 200, BEEP_V_KLAXON }, { TONE_REST, 60, BEEP_V_PURE }, { N_A4, 200, BEEP_V_KLAXON }, { TONE_REST, 60, BEEP_V_PURE },
    { N_A4, 200, BEEP_V_KLAXON }, { TONE_REST, 120, BEEP_V_PURE },
    { N_E7, 30, BEEP_V_BLIP }, { N_C7, 30, BEEP_V_BLIP }, { N_G7, 30, BEEP_V_BLIP }, { N_A6, 30, BEEP_V_BLIP },
    { N_E7, 30, BEEP_V_BLIP }, { TONE_REST, 80, BEEP_V_PURE },
    { N_E5, 150, BEEP_V_LEAD }, { N_C5, 150, BEEP_V_LEAD }, { N_A4, 300, BEEP_V_LEAD }
};
static const tone_step_t TUNE_ERROR[] = {         /* a tritone trill, a noise hit, a low lead: the "no" */
    { N_A5,  120, BEEP_V_TRILL }, { N_C6, 40, BEEP_V_NOISE }, { N_DS5, 180, BEEP_V_LEAD }
};
/* The busy beep: two short low notes when a front-panel press is held by the busy hold (ptt_busy_gate) — the channel
 * is in use. It plays over the received call — the one tone that may — and only while that call's audio is already
 * playing: never while keyed, never by unmuting (tone_req_blocked). */
static const tone_step_t TUNE_BUSY[] = {
    { N_E5, 90, BEEP_V_LEAD }, { TONE_REST, 70, BEEP_V_PURE }, { N_E5, 90, BEEP_V_LEAD }
};
/* The talk permit: a short rising pair — "go, talk now" — before a front-panel DMR key-down (main.c
 * ptt_permit_gate): after a press the busy hold held (After Hold), or on every key (Every Key, stock's Talk Permit
 * Digital: stock plays tone 0x13 at the key-down and holds the voice start for it). */
static const tone_step_t TUNE_PERMIT[] = {
    { N_C6, 60, BEEP_V_LEAD }, { TONE_REST, 30, BEEP_V_PURE }, { N_G6, 90, BEEP_V_LEAD }
};
static const tone_step_t TUNE_INTRO[] = {         /* `tone intro` only: a short keygen loop (Am-F-C-G + lead) */
    { N_A5, 180, BEEP_V_MIN }, { N_A5, 180, BEEP_V_MIN }, { N_F5, 180, BEEP_V_MAJ }, { N_F5, 180, BEEP_V_MAJ },
    { N_C6, 180, BEEP_V_MAJ }, { N_C6, 180, BEEP_V_MAJ }, { N_G5, 180, BEEP_V_MAJ }, { N_G5, 180, BEEP_V_MAJ },
    { N_E6,  90, BEEP_V_LEAD }, { N_A6, 90, BEEP_V_LEAD }, { N_C7, 90, BEEP_V_LEAD }, { N_B6, 90, BEEP_V_LEAD },
    { N_A6, 180, BEEP_V_LEAD }, { N_E6, 180, BEEP_V_LEAD }, { N_C7, 40, BEEP_V_NOISE }, { N_A6, 300, BEEP_V_LEAD }
};

typedef struct { const char *name; const tone_step_t *s; uint8_t n; } tune_t;
static const tune_t g_tunes[] = {
    { "boot",   TUNE_BOOT,   (uint8_t)(sizeof(TUNE_BOOT)  /sizeof(TUNE_BOOT[0]))   },
    { "key",    TUNE_KEY,    (uint8_t)(sizeof(TUNE_KEY)   /sizeof(TUNE_KEY[0]))    },
    { "notify", TUNE_NOTIFY, (uint8_t)(sizeof(TUNE_NOTIFY)/sizeof(TUNE_NOTIFY[0])) },
    { "error",  TUNE_ERROR,  (uint8_t)(sizeof(TUNE_ERROR) /sizeof(TUNE_ERROR[0]))  },
    { "roger",  TUNE_ROGER,  (uint8_t)(sizeof(TUNE_ROGER) /sizeof(TUNE_ROGER[0]))  },
    { "intro",  TUNE_INTRO,  (uint8_t)(sizeof(TUNE_INTRO) /sizeof(TUNE_INTRO[0]))  },
    { "lowbatt", TUNE_LOWBATT, (uint8_t)(sizeof(TUNE_LOWBATT)/sizeof(TUNE_LOWBATT[0])) },   /* = TUNE_IDX_LOWBATT */
    { "busy",   TUNE_BUSY,   (uint8_t)(sizeof(TUNE_BUSY)  /sizeof(TUNE_BUSY[0]))   },   /* = TUNE_IDX_BUSY */
    { "permit", TUNE_PERMIT, (uint8_t)(sizeof(TUNE_PERMIT)/sizeof(TUNE_PERMIT[0])) },   /* = TUNE_IDX_PERMIT */
};
#define TUNE_N ((int)(sizeof(g_tunes)/sizeof(g_tunes[0])))
/* tone_play() takes a raw index into the table above, so the two must not drift. tone_play() silently returns on an
 * out-of-range index — which would make a roger beep that never sounds look exactly like one that is switched off.
 * The assert makes appending a tune without updating this a build failure rather than a silent no-op. */
#define TUNE_IDX_ROGER 4
#define TUNE_IDX_LOWBATT 6
#define TUNE_IDX_BUSY 7
#define TUNE_IDX_PERMIT 8
_Static_assert(TUNE_N == 9, "a tune was added/removed: re-check TUNE_IDX_ROGER/LOWBATT/BUSY/PERMIT and tone_poll's switch");

static const tone_step_t *g_tone_seq = 0;    /* current tune, 0 = idle            */
static uint8_t  g_tone_on = 1;               /* the key click (`tone off`, menu Beep) — nothing else */
static tone_step_t g_tone_one[1];            /* `tone <note> <ms>` backing store  */
static uint8_t  g_tone_remute = 0;           /* output was muted before the tune  */
/* g_out_writes (engine.inc.c) right after the tune's own unmute: tone_stop puts the mute back only if no other writer
 * has touched the output since. remute-yielded counts the times one had (the FM 0x10, a DMR arm or call end). */
static uint32_t g_tone_out_writes = 0, g_tone_remute_yielded = 0;
/* The tone ledger — where every request went. A tone is a request that may be held, dropped or refused on its way
 * to the speaker; without this a lost tone is indistinguishable from a silent one. raised/started are per request
 * kind; drop_* are the key-click drops by reason; plays are split by USB presence (g_usb_present_last) because
 * bench readings are taken plugged in and ear tests unplugged. Since boot. */
/* Note: this enum is a priority ladder — tone_request() keeps the higher value. ROGER sits above NOTIFY (a stray
 * notification must not swallow the end-of-over cue, which is time-critical) and below ERROR (something being wrong
 * still wins). BUSY sits just above KEY: momentary like the click (dropped, never queued late), and below everything
 * that must be heard. PERMIT sits just above BUSY: momentary too (a press waits for it, so a lost one must not stall
 * the key — it is dropped, and the PTT gate keys at its bound anyway). */
enum { TONE_REQ_NONE = 0, TONE_REQ_KEY, TONE_REQ_BUSY, TONE_REQ_PERMIT, TONE_REQ_BOOT, TONE_REQ_NOTIFY, TONE_REQ_ROGER, TONE_REQ_LOWBATT,
       TONE_REQ_ERROR, TONE_REQ__N };
_Static_assert(TONE_REQ__N == 9, "the tone ledger names (kn[]) list every request kind");
static uint32_t g_tone_raised[TONE_REQ__N], g_tone_started[TONE_REQ__N];
static uint32_t g_tone_drop_noload = 0, g_tone_drop_tx = 0, g_tone_drop_rx = 0, g_tone_refused = 0;
static uint32_t g_tone_play_usb = 0, g_tone_play_nousb = 0;

/* Is the audio path actually in use? A tone must not talk over voice.
 *
 * Not g_mode_armed: armed means "the SCT is in DMR mode", the normal state of a switched-on radio, so every tune
 * would be refused. Not "armed and not muted" either: the DMR path drives HPL through the SCT codec relay, not
 * through hw_mute(), so g_muted does not track a call at all (two writers, one register, and the engine's shadow is
 * not the truth).
 *
 * What is true: the SCT's SLOT_FOUND counter advances only while a call is actually being received, so "it moved
 * recently" is an honest RX-call test for DMR, and g_tx_active is definitive for TX. On an analog channel the SCT is
 * not in the audio path at all and the counter never moves, so analog_rx_open() is the other half. */
#define TONE_CALL_QUIET_MS 500u

static int tone_rx_call_active(void)
{
    /* The terminator short-circuits the quiet timer. tone_roger_rx() fires on radio_rx_call_active()'s falling
     * edge, which the terminator makes crisp; without this the request would land here and wait 500 ms of silence
     * from the last slot event — which the terminator burst itself is — and the early edge would buy nothing. This is
     * not a second opinion about whether a call is up — it is the same fact, from the same single reader, reaching
     * the other predicate that needs it. */
    if(radio_call_ended()) return 0;           /* the far end sent a terminator: the over is finished */
    /* Analog counts as busy too. Everything below is built on the SCT's SLOT_FOUND counter, which never advances on
     * an analog channel, so without this a key click or a notify beep would play straight over a received FM voice.
     * Same accessor the call-active predicate uses (audio.inc.c), so the two cannot disagree about whether an analog
     * call is up — the accessor, not g_sq_state, so the MODE_ANALOG staleness rule is applied in one place. */
    if(analog_rx_open()) return 1;
    /* a slot found within TONE_CALL_QUIET_MS, timed at the event (mode_dmr.inc.c radio_rx_sync_within). Do not keep
     * a private sampler of g_ctl_7f advanced only when a tone asks: after a quiet spell the first request would see
     * the counter "moved" (by a call long over), call it a live call, and hold that for 500 ms — dropping the talk
     * permit on the first press after a received call that ended without its terminator. */
#ifndef TONE_FAULT_SAMPLED_SLOTS     /* R-C3: check_local_tone busy-beep rule FAILS */
    return radio_rx_sync_within(TONE_CALL_QUIET_MS);
#else
    static uint32_t s_seen, s_ms;
    if(g_ctl_7f != s_seen){ s_seen = g_ctl_7f; s_ms = g_boot_ms; return 1; }
    return (uint32_t)(g_boot_ms - s_ms) < TONE_CALL_QUIET_MS;
#endif
}

static int tone_busy_blocked(void){ return (g_tx_active || tone_rx_call_active()); }
/* A request's own rule: the busy beep plays over a received call, but only while its audio already plays — never
 * keyed, never by unmuting (a muted call may be one the nibble guard is holding back). Everything else:
 * tone_busy_blocked. */
static uint8_t g_tone_over_voice;   /* the request kind across its tone_start (BUSY / PERMIT only), 0 = an ordinary tune */
static int tone_req_blocked(uint8_t k){
    /* No tone before the boot arm's verdict, nor while an arm is queued. tone_start's hw_unmute() converges the engine
     * shadow, and the boot chime's — the first converge after a power-up — would send the whole receive front
     * (PROCESS_MODE, CARRIER_READY, CC, call slot, demod, a TYPE-0x02 frame ...) into an SCT that has not had its cold
     * entry, ahead of the AMBE VOCODER_SEL load; the load can then end in `20 43` and a dead SCT. Stock's converge
     * cannot do that: its step 1 is VOCODER_SEL and the pass stops there until the load echoes, so stock's cold entry
     * is 2d -> 79 -> the load -> the front. Queued tones (the chime) play after the arm; a key click is dropped. */
    if(!g_boot_arm_done || g_boot_arm_pending) return 1;
    if(k == TONE_REQ_BUSY) return g_tx_active || g_muted;   /* R-C3: check_local_tone check_busy_beep (its mutant drops g_muted) */
    /* the talk permit sounds before this radio keys, once the busy hold says the channel is clear — it may unmute an
     * idle output, never a muted received call (one the nibble guard may be holding back) */
    if(k == TONE_REQ_PERMIT) return g_tx_active || (g_muted && tone_rx_call_active());
    return tone_busy_blocked();
}

static void tone_stop(void)
{
    g_tone_seq = 0;
    beep_stop();                                     /* the MCU tone generator off, PB9 analog (stock end state) */
    if(g_tone_amp){ g_tone_amp = 0u; stock_indicator_update(1, radio_rx_call_active(), 0); }
    /* Restore the output stage only if nothing else has taken it over meanwhile. A call can come up while a tune is
     * still playing (tone_start refuses to start during one, but cannot stop one from arriving), and the DMR path
     * unmutes to deliver voice — re-muting would silence it. "Taken over" is also a write of the output by its owner,
     * not only a call that is up now: the SCT's FM 0x10 unmute can land inside a boot jingle on a power-up into FM,
     * and re-muting over it silences FM for the whole boot. g_out_writes moving since the tune's own unmute = someone
     * else wrote. */
    if(g_tone_remute && !tone_busy_blocked()){
        if(g_out_writes == g_tone_out_writes) hw_mute(); else g_tone_remute_yielded++;
    }
    g_tone_remute = 0;
}

/* The one start path. Non-blocking: the first note fires here, the rest are advanced by
 * tone_service(). Silently does nothing if a call is up — a bleep is never worth disturbing voice
 * for. (The Beep setting gates only the key click, in tone_poll.) */
static void tone_start(const tone_step_t *seq, uint8_t n)
{
    if(!seq || !n){ g_tone_refused++; return; }   /* Beep Off applies to the key click only — see tone_poll */
    /* the busy beep and the talk permit have their own rule (tone_req_blocked) */
    if(g_tone_over_voice ? tone_req_blocked(g_tone_over_voice) : tone_busy_blocked()){ g_tone_refused++; return; }
    /* No host codec routing write (P1_R12 "HPL <- L-DAC"): tones are the MCU's own PWM (beep.inc.c), the codec DAC
     * is not in the tone path, and stock sends none. P1_R12 is an SCT-private routing register: the SCT rejects the
     * relay with errcode 0x06 "error in processing field". */
    /* Volume: the tone rides the user's setting and never sets its own gain. hw_unmute() applies g_out_gain — the
     * volume pot's value through stock's curve — so a bleep is exactly as loud as the audio the user has chosen, and
     * can never be louder. Turned down, so is the beep; muted, the beep is silent. */
    g_tone_remute = g_muted;
    if(g_muted) hw_unmute();
    g_tone_out_writes = g_out_writes;   /* after its own unmute: a later write is another writer's */
    g_tone_seq = seq;
    g_tone_amp = 1u; stock_indicator_update(1, radio_rx_call_active(), 0);   /* open the audio gate (stock's PA7) */
    /* Key tone cap: the key click follows the volume knob down to nothing but never above what the knob gives at
     * TONE_KEY_MAX_PCT % (the percentage the screen shows). Every other tune follows the knob. */
    uint8_t pct = g_vol_pct;
    if(seq == TUNE_KEY && pct > TONE_KEY_MAX_PCT) pct = TONE_KEY_MAX_PCT;
    beep_play(seq, n, hw_vol_level(pct));            /* the whole tune, sample-accurate, in the TIMER4 ISR */
    if(g_usb_present_last == 1u) g_tone_play_usb++; else g_tone_play_nousb++;   /* ledger: 0xFF = USB never seen */
}

/* Start one of the named tunes in g_tunes. */
static void tone_play(int idx)
{
    if(idx < 0 || idx >= TUNE_N) return;
    tone_start(g_tunes[idx].s, g_tunes[idx].n);
}

/* Has the playing tune finished? One test, read by tone_service() and by tone_sct_work() below — two copies would
 * let "is there work" and "do the work" disagree. The ISR steps the tune; this only sees the end. */
static int tone_note_due(void){ return beep_done(); }

/* Close a finished tune (gates, PB9, re-mute). Called from the foreground poll; costs a compare when idle. */
static void tone_service(void)
{
    if(!g_tone_seq) return;
    if(!tone_note_due()) return;    /* still playing */
    tone_stop();
}

/* Request, don't play. Callers set a flag; only tone_poll() — in the console thread's idle loop — ever touches the
 * SCT. Two reasons, both real rather than stylistic:
 *
 *  1. Re-entrancy. ui_notify() is called from inside device-failure handling, i.e. from code that is already
 *     mid-transaction on the HPI bus. Playing a tone there would re-enter the very bus whose failure is being
 *     reported. A flag cannot do that.
 *  2. Boot order. The SCT is brought up by the deferred arm, after boot returns — so a boot tone played at
 *     ui_boot_end() would be sent to a baseband that is not running yet. tone_poll() waits for the SCT app
 *     (tone_sct_ready) instead of guessing a delay.
 *
 * Higher kinds win: an error must not be swallowed by a queued key click. */
/* (the request ladder, TONE_REQ_*: declared above the ledger, which it sizes) */
static volatile uint8_t g_tone_req = TONE_REQ_NONE;

static void tone_request(uint8_t kind){ if(kind < TONE_REQ__N) g_tone_raised[kind]++; if(kind > g_tone_req) g_tone_req = kind; }

static void tone_key(void)    { tone_request(TONE_REQ_KEY);    }
static void tone_notify(void) { tone_request(TONE_REQ_NOTIFY); }
static void tone_error(void)  { tone_request(TONE_REQ_ERROR);  }
static void tone_busy(void)   { tone_request(TONE_REQ_BUSY);   }   /* the busy hold's beep (main.c ptt_busy_gate) */
static void tone_permit(void) { tone_request(TONE_REQ_PERMIT); }   /* the talk permit (main.c ptt_permit_gate) */
/* 1 = the talk permit is still queued or sounding (the PTT gate keys once it is not; tone_stop clears g_tone_seq) */
static int tone_permit_pending(void){ return g_tone_req == TONE_REQ_PERMIT || g_tone_seq == TUNE_PERMIT; }
static void tone_lowbatt(void){ tone_request(TONE_REQ_LOWBATT); }   /* battery service (adc.inc.c) */
static void tone_boot(void)   { tone_request(TONE_REQ_BOOT);   }
/* Roger beep mode — a bitmask, so the menu's four options are the four combinations rather than two settings to
 * keep in step. Bit 0 = my over ended (I released PTT). Bit 1 = their over ended (the station I am hearing stopped).
 * Both are heard in my speaker; the difference is whose transmission ended. Value 1 means "My Over", as the older
 * boolean did, so an older prefs bank restores with no version bump.
 *
 * Why the receiver's beep is not transmitted: the receiving radio already knows the over ended — the transmission
 * stopped — so it can sound its own cue for free. Transmitting one (VOCODER_TONE) would cost 180-700 ms of extra
 * key-down on every over (the pump blocks ~140 ms per frame on a starved SCT, see mode_dmr.inc.c), make the far
 * listener hear this radio's tune at this radio's choice of moment, and reach only radios that decode the audio.
 * The receive-side beep is cheaper, is controlled by the person who hears it, and works even when the far end is a
 * stock radio. sct_vocoder_tone() survives as a facility (`sct vtone`, DTMF) — the transmitted-tone mechanism, just
 * not the roger beep. */
enum { ROGER_OFF = 0u, ROGER_MINE = 1u, ROGER_THEIRS = 2u, ROGER_BOTH = 3u };
static uint8_t g_roger_mode = ROGER_OFF;   /* default OFF: opt-in, not a surprise */

/* My over ended: requested at un-key. It is blocked at that instant because g_tx_active is still set, which is right:
 * a non-KEY request stays queued and fires on a later poll once the PA is actually off — so the beep lands after the
 * over, not over the top of it. */
static uint32_t g_roger_mine_n = 0, g_roger_theirs_n = 0;   /* roger requests by whose over ended (since boot) */
static uint32_t g_roger_unkey_ms = 0;     /* k_ticks of MY last un-key (0 = never) — see tone_roger_rx */
/* Every over's un-key (voice and data, from dmr_drv_tx_unkey) — the own-tail rule in tone_roger_rx needs it. */
static void tone_unkey_note(void) { g_roger_unkey_ms = k_ticks ? k_ticks : 1u; }
/* My voice over ended — called from dmr_over() only, never for a background data over. */
static void tone_roger(void)
{
    if(g_roger_mode & ROGER_MINE){ g_roger_mine_n++; tone_request(TONE_REQ_ROGER); }
}

/* Their over ended — the whole of the far-end roger beep, and it transmits nothing.
 *
 * radio_rx_call_active() (mode_dmr.inc.c) is "a CHAN_D delivery inside the last 400 ms". Its falling edge is the end
 * of a received over, so that edge is the entire mechanism. Sampled here rather than in the RX path on purpose: the
 * tone framework already owns "when may a tone sound", and the RX path must not grow a second opinion about it.
 *
 * Note: the edge is late by up to 400 ms when the terminator is missed — that window distinguishes "the over ended"
 * from "one frame was dropped", and shortening it would make a gap in a live call beep. The inbound terminator is
 * parsed, so the normal case is a crisp edge and the 400 ms window is only the fallback; the 500 ms slot-quiet test
 * in tone_rx_call_active() knows the same fact, so it does not re-impose the delay here.
 *
 * Not DMR only: radio_rx_call_active() consults analog_rx_open() (audio.inc.c), stock's own squelch gate g_sq_state
 * qualified by MODE_ANALOG, so the falling edge fires on an analog channel too, from the same one predicate — the
 * tone framework knows nothing about modes. */
/* A "call" that begins during or just after my own over is not theirs: with Roger = Both, a tapped PTT can make the
 * sender's own receive side briefly see a call right after its short over and then see it end, firing the "their
 * over" roger too. A real reply cannot start that soon: the far user has to hear this over end first. So a received
 * call only counts as theirs if it rose while this radio was not keyed and at least ROGER_OWN_TAIL_MS after its last
 * un-key; otherwise its fall is dropped (and counted). */
#define ROGER_OWN_TAIL_MS 1000u
static uint8_t g_roger_rx_was = 0;        /* previous radio_rx_call_active(), for the edge */
static uint8_t g_roger_rx_own = 0;        /* the call now up rose during/just after my over */
static uint32_t g_roger_rx_rise = 0;      /* k_ticks when the call now up rose */
static uint32_t g_roger_theirs_dropped = 0, g_roger_data_dropped = 0;
/* A data over is not an over: background control bursts (time sync, Auto Power probe, Radio Check, pairing) must
 * not play the roger. A received call during which a control burst arrived (ctlb_rx_route77 stamps g_ctlb_route_tk)
 * is a data over: its fall is dropped and counted. The sending half is dmr_over-only (mode_dmr.inc.c). */
static void tone_roger_rx(void)
{
    uint8_t now = radio_rx_call_active() ? 1u : 0u;
    if(now && !g_roger_rx_was){
        g_roger_rx_rise = k_ticks;
        g_roger_rx_own = (uint8_t)(g_tx_active || (g_roger_unkey_ms && (uint32_t)(k_ticks - g_roger_unkey_ms) < ROGER_OWN_TAIL_MS));
    }
    if(g_roger_rx_was && !now && (g_roger_mode & ROGER_THEIRS)){
        uint8_t data = (uint8_t)(g_ctlb_route_tk && (int32_t)(g_ctlb_route_tk - g_roger_rx_rise) >= -(int32_t)ROGER_OWN_TAIL_MS);
        if(g_roger_rx_own) g_roger_theirs_dropped++;
        else if(data) g_roger_data_dropped++;
        else { g_roger_theirs_n++; tone_request(TONE_REQ_ROGER); }
    }
    g_roger_rx_was = now;
}

/* Called every pass of the main loop. Advances a playing tune, then starts a requested one when the
 * hardware is actually able to sound it. */
static void tone_poll_locked(void);   /* below: the SCT half, run under g_bus */

/* Decide without the bus; lock only to send. A request that is queued but blocked — the "Their Over" roger raised at
 * the end of a received call and held, by design, until this radio's own over is done — must not make every pass of
 * the console idle loop wait for g_bus, which t_service holds for up to a second per pass through a call (4 s with a
 * carrier). That loop is also where the PTT is polled: taking the lock first stretches the poll gap to ~8 s, so
 * presses are seen late (a 4 s press airs 53-59 slots instead of 61-63) or not at all. The tests below read only RAM
 * state, so they need no bus; the lock is taken only when a note is due or a request can actually start. A key click
 * that cannot sound is still dropped here. */
/* Which tone gates must be closed now (tgate.inc.c) — read by tone_sct_work and acted on by tone_poll_locked. */
static uint8_t tone_gate_due(void){ return tgate_due(&g_tgate, g_sct_gen, g_tone_seq != 0, g_tx_active != 0, DWT_CYCCNT, CYCLES_PER_MS); }

/* "May a tone start?" asks whether the SCT app is running — not the load-once latch g_sct_loaded. That latch is set
 * only by sct_boot() (sct.inc.c); a power-up loads the SCT through audio_boot_seq -> sct_boot_stream(), which never
 * sets it, so on a radio used standalone the latch stays 0 forever: every key click would be dropped and the boot
 * jingle would queue forever. The SCT still matters to a tone — tone_start's hw_unmute() converges the codec through
 * it — so a tone waits for the app, and g_sct_boot_status (0x01/0x0a, set by sct_boot_stream on every load path,
 * the same test the status bar reads) is that fact. The beep itself (TIMER3/TIMER4/PB9, beep.inc.c) needs no SCT. */
static int tone_sct_ready(void){ return g_sct_boot_status == 0x01 || g_sct_boot_status == 0x0a; }

static int tone_sct_work(void)
{
    if(tone_sct_ready() && tone_gate_due()) return 1;      /* a tone left sounding: close it (needs the bus). The
                                                            * app test, not the load-once latch (tone_sct_ready) */
    if(g_tone_seq) return tone_note_due();                 /* a tune is playing: only when its step is due */
    if(g_tone_req == TONE_REQ_NONE) return 0;              /* idle */
    if(!tone_sct_ready() || tone_req_blocked(g_tone_req)){  /* queued but cannot sound yet */
        if(g_tone_req == TONE_REQ_BUSY || g_tone_req == TONE_REQ_PERMIT){ g_tone_req = TONE_REQ_NONE; g_tone_refused++; return 0; }   /* momentary: dropped */
        if(g_tone_req == TONE_REQ_KEY){                    /* a late click is worse than none */
            g_tone_req = TONE_REQ_NONE;
            if(!tone_sct_ready()) g_tone_drop_noload++; else if(g_tx_active) g_tone_drop_tx++; else g_tone_drop_rx++;
        }
        return 0;                                          /* the rest stay queued; no bus taken */
    }
    return 1;
}

/* `tone <name> <seconds>` — play a named tune later, so it can be heard: the speaker is muted while USB is
 * connected, and every console command needs USB. Queue it, unplug, listen. One pending at a time; idx -1 = none. */
static int8_t   g_tone_later_idx = -1;   /* the g_tunes index queued by `tone <name> <sec>`; -1 = none */
static uint32_t g_tone_later_at;         /* k_ticks when it is due */
static void tone_later_poll(void){
    if(g_tone_later_idx < 0 || (int32_t)(k_ticks - g_tone_later_at) < 0 || tone_busy_blocked()) return;
    int i = g_tone_later_idx; g_tone_later_idx = -1;
    tone_play(i);
}
static void tone_poll(void)
{
    tone_later_poll();
    /* Sample the received-call edge every pass, before the early-outs below. It must run even when a tune is playing
     * or nothing is queued, or the edge is simply missed and the beep never happens — an edge detector that only runs
     * when convenient is not an edge detector. */
    tone_roger_rx();
    if(!tone_sct_work()) return;   /* nothing to send this pass — decided without the bus (tone_sct_work) */
    /* Under g_bus, like its sibling sct_cap_poll() in the same loop: this runs in the console thread's idle loop,
     * outside dispatch(), so it does not hold the bus, and every note is an SCT write plus an ACK drain. Without the
     * lock, the boot tune can go out while t_service is mid-arm, into the ~1.5 s AMBE load, and the SCT then never
     * asserts RDY again. Blocking here is correct: the lock is recursive (a command waiting for a key already holds
     * it), and a tone waits for the bus exactly as a console command does — but only once there is something to send
     * (tone_sct_work above), or a queued-but-blocked request would stall the PTT poll in this loop. */
    k_mutex_lock(&g_bus);
    tone_poll_locked();
    k_mutex_unlock(&g_bus);
}

/* tone_poll()'s SCT half: advance a playing tune, then start a requested one. Caller holds g_bus. */
static void tone_poll_locked(void)
{
    /* Close a tone nobody owns, and retry an off the SCT did not confirm — before anything else, every pass. The
     * writers (sct_local_tone / sct_vtone_desc) record each gate; this is the only place that acts on the record. */
    uint8_t d = tone_sct_ready() ? tone_gate_due() : 0u;   /* the same app test as the start gate, not g_sct_loaded */
    if(d){
        g_tgate.retry_cyc = DWT_CYCCNT;
        if((d & TGATE_LOCAL) && sct_local_tone(0, 0))     g_tgate.closed++;
        if((d & TGATE_VOC)   && sct_vtone_desc(0, 0, "vtone")) g_tgate.closed++;
    }
    tone_service();
    if(g_tone_req == TONE_REQ_NONE || g_tone_seq) return;   /* nothing queued, or still playing */

    if(!tone_sct_ready() || tone_req_blocked(g_tone_req)){
        if(g_tone_req == TONE_REQ_BUSY || g_tone_req == TONE_REQ_PERMIT){ g_tone_req = TONE_REQ_NONE; g_tone_refused++; return; }   /* momentary (busy, talk permit): dropped */
        /* A key click is a momentary acknowledgement: playing it seconds late is worse than not at
         * all, so it is dropped. Boot/notify/error stay queued until they can actually be heard. */
        if(g_tone_req == TONE_REQ_KEY){
            g_tone_req = TONE_REQ_NONE;
            if(!tone_sct_ready()) g_tone_drop_noload++; else if(g_tx_active) g_tone_drop_tx++; else g_tone_drop_rx++;
        }
        return;
    }
    uint8_t k = g_tone_req; g_tone_req = TONE_REQ_NONE;
    if(k < TONE_REQ__N) g_tone_started[k]++;
    switch(k){
        /* The Beep setting silences the key click and nothing else: the roger beep has its own setting, and the
         * error tone and the low-battery alarm must sound (a radio that dies with no warning). */
        case TONE_REQ_KEY:    if(g_tone_on) tone_play(1); else g_tone_refused++; break;
        case TONE_REQ_BOOT:   tone_play(0); break;
        case TONE_REQ_ROGER:  tone_play(TUNE_IDX_ROGER); break;
        case TONE_REQ_LOWBATT:tone_play(TUNE_IDX_LOWBATT); break;
        case TONE_REQ_NOTIFY: tone_play(2); break;
        case TONE_REQ_ERROR:  tone_play(3); break;
        case TONE_REQ_BUSY:   g_tone_over_voice = TONE_REQ_BUSY; tone_play(TUNE_IDX_BUSY); g_tone_over_voice = 0u; break;
        case TONE_REQ_PERMIT: g_tone_over_voice = TONE_REQ_PERMIT; tone_play(TUNE_IDX_PERMIT); g_tone_over_voice = 0u; break;
        default: break;
    }
}

static void cmd_tone(int argc, char *argv[])
{
    if(argc > 1 && streq(argv[1], "off")){ g_tone_on = 0; tone_stop(); puts_("key click OFF (roger, alarms and notices still sound)\n"); return; }
    if(argc > 1 && streq(argv[1], "on")) { g_tone_on = 1; puts_("key click ON\n"); return; }
    if(argc > 2){                                        /* `tone <name> <seconds>`: play later (unplug to hear) */
        for(int i = 0; i < TUNE_N; i++){
            if(!streq(argv[1], g_tunes[i].name)) continue;
            uint32_t sec = parse_dec(argv[2], 0);
            if(!sec || sec > 600u){ puts_("usage: tone <name> <seconds 1..600>\n"); return; }
            g_tone_later_idx = (int8_t)i; g_tone_later_at = k_ticks + sec * 1000u;
            puts_("tone "); puts_(g_tunes[i].name); puts_(" will play in "); putdec(sec); puts_(" s — unplug USB to hear it\n");
            return;
        }
    }
    if(argc > 2){                                        /* `tone <note-index> <ms> [voice]` — raw test */
        int ok = 1; uint32_t n = parse_num(argv[1], &ok);
        int ok2 = 1; uint32_t ms = parse_num(argv[2], &ok2);
        int ok3 = 1; uint32_t vc = (argc > 3) ? parse_num(argv[3], &ok3) : 0u;
        if(!ok || !ok2 || !ok3 || n >= N_COUNT || !ms || ms > 2000 || vc >= BEEP_V_COUNT){
            puts_("usage: tone <note 0.."); putdec(N_COUNT-1); puts_("> <ms 1..2000> [voice 0.."); putdec(BEEP_V_COUNT-1);
            puts_("]   (HEX by default; d100 = 100 decimal)\n"
                  "  voices: 0 square, 1 blip, 2 lead (PW sweep), 3 major arp, 4 minor arp, 5 triangle, 6 noise, 7 trill,\n"
                  "          8 Hy-Gain pee (sine glide), 9 Hy-Gain witt (sine glide)\n");
            return;
        }
        if(tone_busy_blocked()){ puts_("REFUSED: TX keyed or a call is being received — tones never talk over voice\n"); return; }
        g_tone_one[0].note = (uint8_t)n; g_tone_one[0].ms = (uint16_t)ms; g_tone_one[0].voice = (uint8_t)vc;
        tone_start(g_tone_one, 1);                   /* sequenced, so it is STOPPED after ms */
        puts_("note "); putdec(n); puts_(" = "); putdec(g_tone_notes[n].hz); puts_(" Hz for ");
        putdec(ms); puts_(" ms  amp PE3="); putdec(pin_pe3_amp_get()); puts_(" PA7="); putdec(pin_pa7_audio_get());
        puts_("\n");   /* the amp state as the tone starts — the instrument for "playing but silent" */
        return;
    }
    if(argc > 1){
        for(int i = 0; i < TUNE_N; i++){
            if(streq(argv[1], g_tunes[i].name)){
                if(tone_busy_blocked()){ puts_("REFUSED: TX keyed or a call is being received\n"); return; }
                tone_play(i); puts_("playing "); puts_(g_tunes[i].name); putc_('\n'); return;
            }
        }
    }
    puts_("tone boot|key|notify|error|roger|intro|lowbatt [<seconds> = play later] | <note> <ms> [voice] | on | off\n");
    puts_("  key-click="); puts_(g_tone_on ? "ON" : "OFF");
    puts_("  notes=0.."); putdec(N_COUNT-1); puts_(" (C4..B7)  engine: TIMER3 PWM on PB9, TIMER4 @ ");
    putdec(BEEP_FS); puts_(" Hz (stock's MCU beep hardware)\n");
    puts_("  beep: plays="); putdec(g_beep_plays); puts_(" samples="); putdec(g_beep_isr);
    puts_(beep_done() ? " idle" : " SOUNDING"); puts_("  PB9="); puthex((BEEP_GPIOB_CTL1 >> 4) & 0xFu, 1);
    puts_(" (b=PWM out, 0=analog)  level="); putdec(hw_vol_level(g_vol_pct)); putc_('\n');
    /* the ledger (see g_tone_raised) */
    { static const char *const kn[TONE_REQ__N] = { "-", "key", "busy", "permit", "boot", "notify", "roger", "lowbatt", "error" };
      puts_("  ledger raised/started:");
      for(int k = 1; k < (int)TONE_REQ__N; k++){ putc_(' '); puts_(kn[k]); putc_('='); putdec(g_tone_raised[k]); putc_('/'); putdec(g_tone_started[k]); }
      puts_("  pending="); puts_(kn[g_tone_req < TONE_REQ__N ? g_tone_req : 0]); putc_('\n');
      puts_("  key drops: sct-not-up="); putdec(g_tone_drop_noload); puts_(" tx="); putdec(g_tone_drop_tx);
      puts_(" rx-call="); putdec(g_tone_drop_rx); puts_("  refused="); putdec(g_tone_refused);
      puts_("  remute-yielded="); putdec(g_tone_remute_yielded);   /* the output's owner wrote it during a tune */
      puts_("  plays usb-in="); putdec(g_tone_play_usb); puts_(" UNPLUGGED="); putdec(g_tone_play_nousb);
      puts_("  now: sct-up="); putdec(tone_sct_ready()); puts_(" latch="); putdec(g_sct_loaded ? 1 : 0); puts_(" tx="); putdec(g_tx_active ? 1 : 0);
      puts_(" usb="); putdec(g_usb_present_last); putc_('\n'); }
    /* The roger mode and its counts: configured vs emitted, deliberately — the mode says what was asked for, the
     * counts say what actually fired; never conflate the two. */
    puts_("  roger="); puts_(g_roger_mode == ROGER_OFF    ? "OFF"        :
                             g_roger_mode == ROGER_MINE   ? "MY OVER"    :
                             g_roger_mode == ROGER_THEIRS ? "THEIR OVER" : "BOTH");
    puts_("  rx-call="); puts_(g_roger_rx_was ? "up" : "idle");
    puts_("  roger-src mine="); putdec(g_roger_mine_n); puts_(" theirs="); putdec(g_roger_theirs_n);
    puts_(" reopen-after-end="); putdec(g_rx_reopen_after_end);
    puts_(" own-tail-dropped="); putdec(g_roger_theirs_dropped); puts_(" data-over-dropped="); putdec(g_roger_data_dropped); putc_('\n');
    /* the gate record: what may be sounding right now, and how often an off had to be retried or a leak closed */
    puts_("  gates: local="); puts_((g_tgate.open & TGATE_LOCAL) ? "OPEN" : "closed");
    puts_(" vocoder="); puts_((g_tgate.open & TGATE_VOC) ? "OPEN" : "closed");
    puts_("  unconfirmed-offs="); putdec(g_tgate.fails); puts_(" leaks-closed="); putdec(g_tgate.closed);
    puts_(" (since boot)\n");
    /* the whole pin state, live — comparable with a GPIO snapshot taken during a stock beep (PB CRH=333333b3) */
    /* the beep timers themselves, live: is TIMER3 clocked (APB1EN b2), counting (CNT moves), configured as stock
     * (CHCTL1/CHCTL2/CAR/PSC), and is CH3 not remapped off PB9 (AFIO PCF0 b12 TIMER3_REMAP)? */
    puts_("  T3: ctl0="); puthex(REG(0x40000800u) & 0xFFFFu, 4); puts_(" chctl1="); puthex(REG(0x4000081Cu) & 0xFFFFu, 4);
    puts_(" chctl2="); puthex(REG(0x40000820u) & 0xFFFFu, 4); puts_(" psc="); puthex(REG(0x40000828u) & 0xFFFFu, 4);
    puts_(" car="); puthex(REG(0x4000082Cu) & 0xFFFFu, 4); puts_(" cv="); puthex(REG(0x40000840u) & 0xFFFFu, 4);
    puts_(" cnt="); puthex(REG(0x40000824u) & 0xFFFFu, 4); puts_(","); puthex(REG(0x40000824u) & 0xFFFFu, 4);
    puts_("  T4: ctl0="); puthex(REG(0x40000C00u) & 0xFFFFu, 4); puts_(" psc="); puthex(REG(0x40000C28u) & 0xFFFFu, 4);
    puts_(" car="); puthex(REG(0x40000C2Cu) & 0xFFFFu, 4);
    puts_("  APB1EN="); puthex(REG(0x4002101Cu), 8); puts_(" APB2EN="); puthex(REG(0x40021018u), 8);
    puts_(" PCF0="); puthex(REG(0x40010004u), 8); putc_('\n');
    if(g_beep_snap_seq){                                   /* the in-ISR snapshot (taken unplugged, read after) */
        puts_("  SNAP tune#"); putdec(g_beep_snap_seq); puts_(" @"); putdec(g_beep_snap_n); puts_(" samples: T3 ctl0=");
        puthex(g_beep_snap_t3[0] & 0xFFFFu, 4); puts_(" cv="); puthex(g_beep_snap_t3[1] & 0xFFFFu, 4); puts_(" cnt=");
        puthex(g_beep_snap_t3[2] & 0xFFFFu, 4); puts_("  usb="); putdec(g_usb_present_last); puts_("\n   ");
        for(int pt = 0; pt < 5; pt++){ puts_(" P"); putc_((char)('A' + pt)); putc_(' '); puthex(g_beep_snap[pt][0], 8); putc_(' ');
            puthex(g_beep_snap[pt][1], 8); putc_(' '); puthex(g_beep_snap[pt][2] & 0xFFFFu, 4); }
        putc_('\n');
    }
    puts_("  ports (CRL CRH ODR):");
    for(int pt = 0; pt < 5; pt++){
        uint32_t b = GPIO_BASE((uint32_t)pt);
        puts_("  P"); putc_((char)('A' + pt)); putc_(' ');
        puthex(REG(b + 0x00u), 8); putc_(' '); puthex(REG(b + 0x04u), 8); putc_(' '); puthex(REG(b + 0x0Cu) & 0xFFFFu, 4);
    }
    putc_('\n');
    puts_("  amp: PE3="); putdec(pin_pe3_amp_get()); puts_(" PA7="); putdec(pin_pa7_audio_get());
    puts_(" tone-holds-amp="); putdec(g_tone_amp); puts_("  (a tone opens the amp; idle with no call = 0)\n");
    puts_("  tones are the MCU's PWM (stock's key-beep hardware) with a SID-style voice; `sct tone` is the SCT's own\n"
          "  LOCAL_TONE (stock does NOT use it for key beeps).\n"
          "  roger transmits NOTHING: THEIR OVER fires on the falling edge of a received call.\n"
          "  REFUSED only while TX is keyed or a call is being received.\n");
}

/* tgate.inc.c — the tone gates: a tone the SCT is sounding gets closed, and the close is confirmed.
 *
 * Why: two SCT fields sound a tone that runs until stopped: LOCAL_TONE (0x1f: key beep, notify, roger, `sct tone`; the
 * descriptor's duration is 0xFF.., "run until stopped") and VOCODER_TONE (0x08: DTMF over DMR and `sct vtone`; a tone
 * frame in the transmitted stream). A single unchecked "off" write is not enough: a refused or unanswered off leaves the
 * tone sounding until something resets the SCT, in practice until the radio is rebooted.
 *
 * What: the device layer records each gate's state as it writes it (tgate_note, called by sct_local_tone and
 * sct_vtone_desc, the one place each field is written, so no caller can bypass it). tgate_due() then says which gate
 * must be closed now, and the tone poll (tones.inc.c) closes it under g_bus:
 *   · an "off" that was not confirmed (no reply, or a NAK) is retried until it is (TGATE_RETRY_MS, backing off);
 *   · LOCAL_TONE open with no tune playing for TGATE_ORPHAN_MS is closed: nothing in the product holds a local tone
 *     longer than a tune note (≤ 2 s, cmd_tone's own limit), so an open gate with no owner is a leak;
 *   · VOCODER_TONE open while not keyed is closed: a transmitted tone has no meaning outside an over, and leaving it
 *     set lets the next over carry it;
 *   · an SCT reset (g_sct_gen moved) closes every gate by itself, so the record is simply cleared.
 * A refused "on" is still recorded as open: the SCT may have acted on a write whose ACK was lost, and a needless off
 * costs one frame where a missed one costs the call.
 *
 * Pure: no MMIO, no SCT calls. Times are DWT cycle counts passed in (wrap-safe deltas; every interval here is far
 * below the 35.79 s CYCCNT period), so tgatehost.c drives it on the host. Included before sct.inc.c, its writer. */

#define TGATE_LOCAL      1u                    /* LOCAL_TONE  field 0x1f — heard by the operator only        */
#define TGATE_VOC        2u                    /* VOCODER_TONE field 0x08 — transmitted, heard at the far end */
#define TGATE_RETRY_MS   100u                  /* an unconfirmed off is re-sent no faster than this ...       */
#define TGATE_BACKOFF    5u                    /* ... doubling per consecutive failure, to 100 ms << 5 = 3.2 s,
                                                * so an SCT that keeps refusing is retried forever without
                                                * flooding the fault ring with one NAK per idle pass        */
#define TGATE_ORPHAN_MS  2000u                 /* longest a LOCAL tone may sound with no tune owning it       */

typedef struct {
    uint8_t  open;          /* gates that may be sounding (TGATE_* bits)                              */
    uint8_t  want_off;      /* gates whose last "off" was not confirmed                               */
    uint32_t gen;           /* g_sct_gen when a gate last opened — a reset since closes them all      */
    uint32_t on_cyc[2];     /* when each gate last opened ([0] LOCAL, [1] VOC)                        */
    uint32_t retry_cyc;     /* last reconcile attempt                                                 */
    uint32_t fails;         /* "off" writes not confirmed (since boot)                                */
    uint8_t  streak;        /* consecutive unconfirmed offs — the retry back-off                      */
    uint32_t closed;        /* gates closed by the reconcile (a leak that would have stayed on)        */
} tgate_t;

static tgate_t g_tgate;

/* Record one gate write. on: an "on" was sent (accepted or not). !on: an "off", accepted = the SCT confirmed it. */
static void tgate_note(tgate_t *g, uint8_t bit, int on, int accepted, uint32_t gen, uint32_t now_cyc)
{
    if (on) {
        g->open |= bit; g->want_off &= (uint8_t)~bit; g->gen = gen; g->streak = 0;
        g->on_cyc[bit == TGATE_VOC] = now_cyc;
        return;
    }
    if (accepted) { g->open &= (uint8_t)~bit; g->want_off &= (uint8_t)~bit; g->streak = 0; return; }
    g->open |= bit; g->want_off |= bit; g->fails++;
    if (g->streak < TGATE_BACKOFF) g->streak++;            /* not confirmed: treat it as still sounding */
}

/* Which gates must be closed now (TGATE_* bits, 0 = none). tune_playing: a tune owns LOCAL (tones.inc.c's sequencer
 * closes it itself at the tune's end); keyed: an over is up, which owns VOC (a DTMF digit is mid-flight). */
static uint8_t tgate_due(tgate_t *g, uint32_t gen, int tune_playing, int keyed, uint32_t now_cyc, uint32_t cyc_per_ms)
{
    if (!g->open) return 0;
    if (g->gen != gen) { g->open = 0; g->want_off = 0; return 0; }   /* an SCT reset closed them */
    if ((uint32_t)(now_cyc - g->retry_cyc) < (TGATE_RETRY_MS << g->streak) * cyc_per_ms) return 0;
    uint8_t d = 0;
    if (g->open & TGATE_LOCAL) {
        if (g->want_off & TGATE_LOCAL) d |= TGATE_LOCAL;
        else if (!tune_playing && (uint32_t)(now_cyc - g->on_cyc[0]) >= TGATE_ORPHAN_MS * cyc_per_ms) d |= TGATE_LOCAL;
    }
    if (g->open & TGATE_VOC) {
        if ((g->want_off & TGATE_VOC) || !keyed) d |= TGATE_VOC;
    }
    return d;
}

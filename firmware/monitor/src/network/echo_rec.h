/* echo_rec.h — the range test's recording: the product use of the capture ring (mode_dmr.inc.c g_rxcap).
 *
 * The radio transmits as normal and also sends a code over the air that asks the other radio to record the audio and
 * play it back. The ring holds 256 sub-frames = 5.1 s and TX can already speak from it (the bench's `hw txpat 7`); this
 * unit is that pair as a product path, with no new buffer.
 *
 * What is kept. With the ring free of the bench (g_rxcap_on == 0) it holds the start of the last received call exactly
 * as this radio's vocoder was fed it (dmr_rx_reinject_one): the decrypted frames, and the silence that stood in for every
 * frame that was missed or could not be decrypted. So an echo of it lets the requester hear what this radio heard, gaps
 * included. Voice arriving after ECHO_REC_GAP_MS without any is a new call and starts the ring again; a call longer than
 * the ring keeps its first RXCAP_SF sub-frames.
 * Note: the relay arm only. The tap is the MCU's re-inject, which exists where the MCU carries the voice — an encrypted
 * call, or a clear one under Clear RX = Relay. Under Clear RX = Stock the chip decodes a clear call by itself and no frame
 * ever reaches the MCU: nothing is recorded, and a request is answered NOVOICE. Recording is unconditional (one append per
 * delivery, which the bench capture modes already cost): whether this radio answers a request is the Range Test Replies
 * setting, in echo_wire.inc.c.
 *
 * What is spoken. While g_echo_tx is set a key's speech is the recording — sub-frame p of the over carries recording
 * frame p's 49 voice bits, pre-encryption, in place of the microphone's — and after its last frame, silence, with the
 * scheduled press that keyed it released (echo_tx_fill). The microphone is never on the air in an echo.
 *
 * Both halves run inside radio loops (the receive re-inject, the transmit relay) and do radio work only — an append and a
 * copy (R-U3). Everything that decides, counts or prints is in echo_wire.inc.c, on the console thread.
 *
 * Included once per program, after g_rxcap / rxcap_put (mode_dmr.inc.c; pingtshost.c after its own ring) — one
 * definition for the firmware and the host test (P1). */
#ifndef ECHO_REC_H
#define ECHO_REC_H
#include <stdint.h>

#define ECHO_EV_VOICE   0xFBu   /* the ring tag of a product sub-frame the vocoder was given from a received frame ...   */
#define ECHO_EV_FILL    0xFAu   /* ... and of the silence that stood in for one (nothing decoded was waiting)             */
#define ECHO_REC_GAP_MS 2000u   /* decoded voice after this long without any starts a new recording. Must not be short: at
                                 * 600 ms a fade of 0.6 s — the very thing a range test is for — ended the recording and
                                 * the echo held only what followed the fade. A call survives 2 s without decoded voice;
                                 * the silence its vocoder was given in between is kept, so the echo has the gap where it
                                 * happened. Silence after the last voice is never spoken (g_echo_rec_vn).                 */
#define ECHO_SF_MS      20u     /* one sub-frame of speech                                                                 */

static uint16_t g_echo_rec_n;      /* sub-frames of the product recording in the ring; 0 = none (or a bench capture took it) */
static uint16_t g_echo_rec_vn;     /* ...up to and including its last VOICE sub-frame: what an echo speaks                    */
static uint16_t g_echo_rec_seq;    /* counts recordings started: which one the ring holds                                    */
static uint32_t g_echo_rec_t0;     /* k_ticks of its first sub-frame ...                                                     */
static uint32_t g_echo_rec_last;   /* ... and of the latest one of that call (kept moving after the ring is full)            */
static uint32_t g_echo_rec_m0;     /* g_menu_ms at its first sub-frame — the phone book's clock, to name its talker          */
static volatile uint8_t  g_echo_tx;      /* this key speaks the recording (set for the echo press, cleared when its over ends) */
static volatile uint16_t g_echo_tx_sf;   /* recording sub-frames put on the air by that key                                   */
static uint32_t g_echo_tx_pos;           /* that key's sub-frame position (its own count: a bench pattern has g_vb_txp)       */

/* A bench capture or a console-loaded clip took the ring: there is no product recording in it any more. */
static void echo_rec_drop(void) { g_echo_rec_n = 0u; g_echo_rec_vn = 0u; }

/* A sub-frame that carries decoded voice: any of its 49 voice bits set. The silence fill and a frame the decrypt could not
 * open reach the vocoder with those bits zero (dmr_rx_ring_put / g_rx_sil). */
static int echo_sf_voice(const uint8_t *c) { return (c[0] | c[1] | c[2] | c[3] | c[4] | c[5] | (c[6] & 0x80u)) != 0; }

/* The receive tap (dmr_rx_reinject_one): the n bytes of 9-byte sub-frames the vocoder was just given. Voice starts and
 * extends a recording; silence is kept only inside one (so the echo has the gap where it happened) — a call that cannot be
 * decrypted, or silence trickling with no call up, never replaces the last good recording. */
static void echo_rec_put(const uint8_t *f, unsigned n, uint32_t now, uint32_t menu_ms, uint8_t rs)
{
    unsigned co; int voice = 0;
    if (g_rxcap_on) return;                                   /* a bench capture / a loaded clip owns the ring */
    for (co = 0; co + 9u <= n; co += 9u) voice |= echo_sf_voice(f + co);
    if (voice) {
#ifndef ECHO_FAULT_NEVER_RESTARTS      /* R-C3: the ring keeps the first call it ever heard -> pingtshost FAILS */
        if (!g_echo_rec_n || (uint32_t)(now - g_echo_rec_last) > ECHO_REC_GAP_MS) {
#else
        if (!g_echo_rec_n) {
#endif
            if (g_echo_tx) return;                            /* the recording is being spoken: not replaced mid-echo */
            g_rxcap_n = 0u; g_echo_rec_vn = 0u; g_echo_rec_seq++; g_echo_rec_t0 = now; g_echo_rec_m0 = menu_ms;
        }
        g_echo_rec_last = now;
    }
#ifndef ECHO_FAULT_SILENCE_STARTS_ONE  /* R-C3: an undecryptable call replaces the recording -> pingtshost FAILS */
    else if (!g_echo_rec_n || (uint32_t)(now - g_echo_rec_last) > ECHO_REC_GAP_MS) return;
#else
    else if (!g_echo_rec_n || (uint32_t)(now - g_echo_rec_last) > ECHO_REC_GAP_MS) {
        g_rxcap_n = 0u; g_echo_rec_vn = 0u; g_echo_rec_seq++; g_echo_rec_t0 = now; g_echo_rec_m0 = menu_ms; g_echo_rec_last = now; }
#endif
    for (co = 0; co + 9u <= n; co += 9u) {
        const int v = echo_sf_voice(f + co);
        rxcap_put(f + co, 9u, v ? ECHO_EV_VOICE : ECHO_EV_FILL, rs);
        if (v) g_echo_rec_vn = g_rxcap_n;                     /* (rxcap_put appends nothing once the ring is full) */
    }
    g_echo_rec_n = g_rxcap_n;
}

/* How much of the recording is decoded voice, in sub-frames. The report's byte: saturates at 255. */
static uint8_t echo_rec_voiced(void)
{
    unsigned v = 0, i;
    for (i = 0; i < g_echo_rec_n; i++) {
#ifndef ECHO_FAULT_COUNTS_SILENCE      /* R-C3: silence counted as heard -> pingtshost FAILS */
        if (g_rxcap_ev[i] != ECHO_EV_VOICE) continue;
#endif
        v++;
    }
    return (uint8_t)(v > 255u ? 255u : v);
}

/* Arm the next key to speak the recording (echo_wire.inc.c, as it schedules the echo's press). */
static void echo_tx_arm(void) { g_echo_tx_pos = 0u; g_echo_tx_sf = 0u; g_echo_tx = 1u; }

/* The transmit tap (the voice relay's pre-encryption stage): `in` is this delivery's n bytes of 9-byte sub-frames from the
 * vocoder. Each sub-frame's 49 voice bits — bytes 0-5 and byte 6 bit 7 — become the recording's at the key's next position;
 * past its last voice sub-frame they are silence and *release is set (the caller ends the scheduled press that keyed the
 * echo): the silence a recording ends in is not air time. The other bits are the relay's own and are left alone (as
 * `hw txpat 7`). */
static void echo_tx_fill(uint8_t *in, int n, uint8_t *release)
{
    int so;
    for (so = 0; so + 9 <= n; so += 9) {
        const uint32_t p = g_echo_tx_pos++;
#ifndef ECHO_FAULT_SPEAKS_TRAILING_SILENCE   /* R-C3: the echo runs on through the silence after the last voice -> pingtshost FAILS */
        if (p >= g_echo_rec_vn) {
#else
        if (p >= g_echo_rec_n) {
#endif
#ifndef ECHO_FAULT_MIC_AFTER_END       /* R-C3: the microphone goes out once the recording has played -> pingtshost FAILS */
            in[so] = in[so + 1] = in[so + 2] = in[so + 3] = in[so + 4] = in[so + 5] = 0u; in[so + 6] &= 0x7Fu;
#endif
            *release = 1u; continue;
        }
        { const uint8_t *c = &g_rxcap[p * 9u]; int k;
          for (k = 0; k < 6; k++) in[so + k] = c[k];
          in[so + 6] = (uint8_t)((in[so + 6] & 0x7Fu) | (c[6] & 0x80u)); }
        g_echo_tx_sf = (uint16_t)(p + 1u);
    }
}
#endif

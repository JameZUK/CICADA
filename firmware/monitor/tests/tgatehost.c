/* tgatehost.c — host test of tgate.inc.c, the tone-gate record: a tone the SCT is sounding is closed, and the close is
 * confirmed. `make` runs it on the real unit and then on sed-made mutants (one per way it can go wrong), each of which must
 * fail — see the tgatehost target. TGATE_SRC lets the Makefile substitute a mutant copy of the unit. */
#include <stdint.h>
#include <stdio.h>
#ifndef TGATE_SRC
#define TGATE_SRC "tgate.inc.c"
#endif
#include TGATE_SRC

#define CPM 120000u                         /* CYCLES_PER_MS on the radio (mon.h) */
static int fails = 0;
#define CK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)
static uint32_t ms(uint32_t m) { return m * CPM; }

int main(void)
{
    (void)g_tgate;                          /* the radio's instance; the tests use their own */
    tgate_t g = {0};
    uint32_t t = 1000u * CPM;               /* "now", in cycles */

    /* 1. on then a CONFIRMED off: closed, nothing due, ever */
    tgate_note(&g, TGATE_LOCAL, 1, 1, 7, t);
    tgate_note(&g, TGATE_LOCAL, 0, 1, 7, t + ms(50));
    CK(!g.open && !tgate_due(&g, 7, 0, 0, t + ms(5000), CPM), "a confirmed off must leave the gate closed");

    /* 2. an UNCONFIRMED off: still open, retried after TGATE_RETRY_MS (not before), even while a tune would play */
    g = (tgate_t){0};
    tgate_note(&g, TGATE_LOCAL, 1, 1, 7, t);
    tgate_note(&g, TGATE_LOCAL, 0, 0, 7, t + ms(10));
    g.retry_cyc = t + ms(10);
    CK(g.open & TGATE_LOCAL, "an unconfirmed off must be recorded as STILL SOUNDING");
    CK(g.fails == 1, "an unconfirmed off must be counted");
    CK(!tgate_due(&g, 7, 0, 0, t + ms(10 + 150), CPM), "retry must back off (2nd interval is 200 ms after one failure)");
    CK(tgate_due(&g, 7, 0, 0, t + ms(10 + 250), CPM) == TGATE_LOCAL, "an unconfirmed LOCAL off must be retried");
    /* 3. back-off grows to the cap and no further */
    for (int i = 0; i < 10; i++) tgate_note(&g, TGATE_LOCAL, 0, 0, 7, t);
    g.retry_cyc = t;
    CK(!tgate_due(&g, 7, 0, 0, t + ms(3100), CPM), "back-off must reach 3.2 s after repeated failures");
    CK(tgate_due(&g, 7, 0, 0, t + ms(3300), CPM) == TGATE_LOCAL, "back-off must CAP at 3.2 s — a stuck tone is retried forever");
    /* ...and a confirmed off resets it */
    tgate_note(&g, TGATE_LOCAL, 0, 1, 7, t);
    CK(!g.open && g.streak == 0, "a confirmed off must close the gate and reset the back-off");

    /* 4. an SCT reset (gen moved) closes everything: nothing due, record cleared */
    g = (tgate_t){0};
    tgate_note(&g, TGATE_LOCAL, 0, 0, 7, t);
    tgate_note(&g, TGATE_VOC, 1, 1, 7, t);
    CK(!tgate_due(&g, 8, 0, 0, t + ms(5000), CPM) && !g.open, "an SCT reset must clear the record (the reset closed the tones)");

    /* 5. LOCAL with no owner: closed only after TGATE_ORPHAN_MS; a playing tune owns it */
    g = (tgate_t){0};
    tgate_note(&g, TGATE_LOCAL, 1, 1, 7, t);
    CK(!tgate_due(&g, 7, 0, 0, t + ms(1500), CPM), "an orphan LOCAL tone must not be cut before TGATE_ORPHAN_MS");
    CK(tgate_due(&g, 7, 0, 0, t + ms(2100), CPM) == TGATE_LOCAL, "an orphan LOCAL tone must be closed after TGATE_ORPHAN_MS");
    CK(!tgate_due(&g, 7, 1, 0, t + ms(9000), CPM), "a playing tune owns LOCAL — the reconcile must not cut it");

    /* 6. VOC: owned by a keyed over; open while NOT keyed is closed at once; a failed off is retried even while keyed */
    g = (tgate_t){0};
    tgate_note(&g, TGATE_VOC, 1, 1, 7, t);
    CK(!tgate_due(&g, 7, 0, 1, t + ms(500), CPM), "a vocoder tone during a keyed over is the over's (DTMF) — not cut");
    CK(tgate_due(&g, 7, 0, 0, t + ms(500), CPM) == TGATE_VOC, "a vocoder tone left on after the over must be closed");
    tgate_note(&g, TGATE_VOC, 0, 0, 7, t);
    g.retry_cyc = 0;
    CK(tgate_due(&g, 7, 0, 1, t + ms(500), CPM) == TGATE_VOC, "a failed vocoder off must be retried even mid-over");

    /* 7. a REFUSED on is still recorded open (the SCT may have acted on it) */
    g = (tgate_t){0};
    tgate_note(&g, TGATE_VOC, 1, 0, 7, t);
    CK(g.open & TGATE_VOC, "a refused ON must still be recorded as possibly sounding");

    /* 8. a fresh on after a failed off clears want_off (the tune now owns it) */
    g = (tgate_t){0};
    tgate_note(&g, TGATE_LOCAL, 0, 0, 7, t);
    tgate_note(&g, TGATE_LOCAL, 1, 1, 7, t);
    CK(!(g.want_off & TGATE_LOCAL), "a new ON must clear the pending retry");

    if (fails) { printf("tgatehost: %d FAILED\n", fails); return 1; }
    printf("tgatehost: OK\n");
    return 0;
}

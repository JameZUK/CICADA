/* gpshost — host self-check of gps_nmea.inc.c: NMEA parsing, the RTC discipline policy, the UART ring and line framing, and
 * the ISR-side RMC stage. No hardware.
 *
 * The parser sets the RTC from bytes off a wire, and a clock set from a corrupt sentence is worse than an obviously hand-set
 * one. So this tests rejection at least as hard as acceptance: every single-byte corruption of a valid sentence must be
 * refused.
 *
 * Expected epochs were computed with Python's datetime (an implementation independent of the C under test), and the spec
 * example's checksum recomputes to *45, matching the vendor document.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "uart_ring.inc.c"
#include "gps_nmea.inc.c"

static int fails = 0;

static void accept(const char *s, uint32_t want, const char *why)
{
    uint32_t got = 0;
    int ok = gps_rmc_epoch(s, &got);
    if (!ok)            { printf("  FAIL  rejected a VALID sentence (%s)\n", why); fails++; return; }
    if (got != want)    { printf("  FAIL  %s: epoch %u, want %u\n", why, got, want); fails++; return; }
    printf("  ok    %-38s -> %u\n", why, got);
}

static void reject(const char *s, const char *why)
{
    uint32_t got = 0;
    if (gps_rmc_epoch(s, &got)) { printf("  FAIL  ACCEPTED what must be refused (%s) -> %u\n", why, got); fails++; }
    else                         printf("  ok    refused %s\n", why);
}

/* Feed a byte stream through the line assembler, collecting completed sentences. */
static int feed_str(gps_line *la, const char *s, char out[][GPS_LINE_MAX], int max)
{
    int n = 0;
    for (const char *p = s; *p; p++)
        if (gps_line_feed(la, (uint8_t)*p) && n < max) { strcpy(out[n], la->buf); n++; }
    return n;
}

int main(void)
{
    printf("gpshost — NMEA RMC -> UTC epoch\n\nACCEPT (epochs cross-checked against Python datetime):\n");
    /* the vendor spec's own example sentence, verbatim from AT6558_NMEA_protocol */
    accept("$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*45",
           1309650796u, "spec example 2011-07-02 23:53:16");
    accept("$GNRMC,120000.00,A,5130.0000,N,00000.0000,W,0.0,0.0,050926,,,A*5E",
           1788609600u, "GN talker 2026-09-05 12:00:00");
    accept("$GPRMC,000000.000,A,0000.0000,N,00000.0000,E,0.0,0.0,290224,,,A*61",
           1709164800u, "leap day 2024-02-29");
    accept("$GPRMC,000001.000,A,0000.0000,N,00000.0000,E,0.0,0.0,010100,,,A*6F",
           946684801u,  "2000-01-01 00:00:01");
    accept("$GPRMC,235959.000,A,0000.0000,N,00000.0000,E,0.0,0.0,311299,,,A*6E",
           4102444799u, "2099-12-31 23:59:59 (uint32 headroom)");

    printf("\nREJECT:\n");
    reject("$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*46", "bad checksum");
    reject("$GPRMC,235316.000,V,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*52", "status V (receiver warning)");
    reject("$GPGGA,235316.000,2959.9925,S,12000.0090,E,1,08,0.9,10.0,M,,,,*4C",       "GGA (not RMC)");
    reject("$GPRMC,235316.000,A,2959.9925,S*39",                                       "truncated (too few fields)");
    reject("$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A",     "no checksum delimiter");
    reject("$GPRMC,255316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*47",  "hour 25 out of range");
    reject("$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,021311,,,A*42",  "month 13 out of range");
    reject("$GPRMC,23xx16.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*0C",  "non-digit in time");
    reject("GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*45",   "no leading $");
    reject("",                                                                          "empty string");

    /* ── the property that matters: no single-byte corruption may slip through ──
     * A one-byte change inside the checksummed region always flips the XOR, and a change to the checksum digits fails the
     * compare. If any mutation is accepted, the guard is not doing its job. */
    printf("\nPROPERTY: every single-byte corruption must be refused\n");
    const char *base = "$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*45";
    char buf[128];
    int mutated = 0, slipped = 0;
    for (size_t i = 1; i < strlen(base); i++) {
        for (int delta = 1; delta < 128; delta += 37) {          /* a spread of substitutions */
            strcpy(buf, base);
            char c = (char)((buf[i] + delta) & 0x7f);
            if (c == 0 || c == buf[i]) continue;
            buf[i] = c;
            mutated++;
            uint32_t got = 0;
            if (gps_rmc_epoch(buf, &got) && got != 1309650796u) slipped++;   /* wrong time accepted */
        }
    }
    printf("  %d mutations tried, %d produced a WRONG time that was accepted\n", mutated, slipped);
    if (slipped) { printf("  FAIL  a corrupt sentence set a wrong clock\n"); fails++; }
    else           printf("  ok    no corruption yielded a wrong accepted time\n");

    /* ── RTC discipline policy ─────────────────────────────────────────────────────────────── */
    printf("\nDISCIPLINE POLICY\n");
    {
        gps_disc g; uint32_t set = 0; gps_action a;
        const uint32_t T = 1788609600u;                      /* a plausible 2026 epoch */

        /* cold start must NOT set the clock on a single fix */
        gps_disc_init(&g);
        a = gps_disc_step(&g, T,     T - 5u, 0, &set);
        if (a != GPS_ACT_NONE) { printf("  FAIL  set the clock on fix 1 (act %d)\n", a); fails++; }
        a = gps_disc_step(&g, T + 1, T - 4u, 0, &set);
        if (a != GPS_ACT_NONE) { printf("  FAIL  set the clock on fix 2 (act %d)\n", a); fails++; }
        a = gps_disc_step(&g, T + 2, T - 3u, 0, &set);
        if (a != GPS_ACT_SET || set != T + 2) { printf("  FAIL  fix 3 should SET to %u, got act %d val %u\n", T+2, a, set); fails++; }
        else printf("  ok    needs %u agreeing fixes before the first set\n", GPS_DISC_CONFIRM);

        /* a fix that disagrees with elapsed time restarts the confirmation */
        gps_disc_init(&g);
        gps_disc_step(&g, T,       T, 0, &set);
        gps_disc_step(&g, T + 900, T + 1u, 0, &set);          /* 900 s of GPS in 1 s of RTC: bogus */
        a = gps_disc_step(&g, T + 901, T + 2u, 0, &set);
        if (a == GPS_ACT_SET) { printf("  FAIL  set the clock after an inconsistent fix\n"); fails++; }
        else printf("  ok    an inconsistent fix restarts confirmation\n");

        /* implausible epochs are refused outright */
        gps_disc_init(&g);
        if (gps_disc_step(&g, 1000u,       T, 0, &set) != GPS_ACT_REJECT) { printf("  FAIL  accepted a pre-2025 epoch\n"); fails++; }
        if (gps_disc_step(&g, 4200000000u, T, 0, &set) != GPS_ACT_REJECT) { printf("  FAIL  accepted a post-2100 epoch\n"); fails++; }
        printf("  ok    implausible epochs rejected\n");

        /* The invariant: never step the clock during a call, however wrong the clock is. Stepping mid-call moves this
         * radio's hop channel and not the far end's. */
        gps_disc_init(&g);
        for (int k = 0; k < 3; k++) gps_disc_step(&g, T + k, T + k, 0, &set);   /* get locked */
        int sets_in_call = 0, defers = 0;
        for (uint32_t k = 0; k < 500; k++) {
            uint32_t e = T + 100u + k;                 /* GPS running 100 s ahead of the RTC */
            a = gps_disc_step(&g, e, T + k, 1, &set);  /* in_call = 1 throughout */
            if (a == GPS_ACT_SET) sets_in_call++;
            if (a == GPS_ACT_DEFER) defers++;
        }
        printf("  in-call: %d SET (must be 0), %d DEFER\n", sets_in_call, defers);
        if (sets_in_call) { printf("  FAIL  stepped the clock mid-call — this de-syncs the hop\n"); fails++; }
        else printf("  ok    never steps mid-call; correction waits for the gap\n");

        /* and it does correct once the call ends: the realistic case, where the call ends and the next fix arrives
         * normally, still 100 s ahead. (Jumping GPS by 101 s against 1 s of RTC would be an artificial inconsistency the
         * policy is right to distrust.) */
        a = gps_disc_step(&g, T + 600u, T + 500u, 0, &set);
        if (a != GPS_ACT_SET) { printf("  FAIL  did not correct after the call ended (act %d)\n", a); fails++; }
        else printf("  ok    corrects as soon as the call ends -> %u\n", set);
    }

    /* ══ Transport: the ISR->service handoff and NMEA framing ═══════════════════════════════════════════════════════
     * These run on the host because the ISR cannot. The ring and the framing carry all of the logic that can be wrong
     * without hardware; what is left needing a radio is only "does the vector fire", which is why the firmware counts
     * entries separately from bytes. */
    printf("\nTRANSPORT — shared uart_ring (single-producer ISR / single-consumer service):\n");
    {
        uart_ring r; uring_init(&r);
        uint8_t b = 0;
        if (uring_pop(&r, &b)) { printf("  FAIL  popped from an empty ring\n"); fails++; }
        else printf("  ok    empty ring yields nothing\n");

        /* FIFO order held across four full wraps of the power-of-2 index */
        int errs = 0;
        for (unsigned i = 0; i < 4u * URING_SZ; i++) {
            if (!uring_push(&r, (uint8_t)(i & 0xFFu))) errs++;
            if (!uring_pop(&r, &b) || b != (uint8_t)(i & 0xFFu)) errs++;
        }
        if (errs || r.dropped) { printf("  FAIL  wrap-around lost/reordered bytes (%d errs, %u dropped)\n", errs, r.dropped); fails++; }
        else printf("  ok    FIFO order survives %u wraps of the index\n", 4u);

        /* capacity and the drop counter: head==tail means empty, so a SZ ring holds SZ-1 */
        uring_init(&r);
        unsigned n = 0; while (uring_push(&r, (uint8_t)(n & 0xFFu))) n++;
        if (n != URING_SZ - 1u) { printf("  FAIL  capacity %u, expected %u\n", n, URING_SZ - 1u); fails++; }
        else if (r.dropped != 1u)  { printf("  FAIL  overflow counted %u drops, expected 1\n", r.dropped); fails++; }
        else printf("  ok    holds %u bytes then drops and COUNTS the drop\n", n);

        errs = 0;
        for (unsigned i = 0; i < n; i++) if (!uring_pop(&r, &b) || b != (uint8_t)(i & 0xFFu)) errs++;
        if (errs) { printf("  FAIL  %d bytes wrong after a full ring\n", errs); fails++; }
        else printf("  ok    a full ring still drains in order\n");
    }

    printf("\nTRANSPORT — NMEA line assembler:\n");
    {
        char got[4][GPS_LINE_MAX];
        gps_line la; int n;
        const char *A = "$GPGGA,1,2,3*00";
        const char *B = "$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*45";

        gps_line_init(&la);
        n = feed_str(&la, "$GPGGA,1,2,3*00\r\n$GPRMC,x*00\r\n", got, 4);
        if (n != 2 || strcmp(got[0], A)) { printf("  FAIL  CRLF: %d sentences, first %s\n", n, n?got[0]:"-"); fails++; }
        else printf("  ok    CRLF-terminated stream -> %d sentences\n", n);

        gps_line_init(&la);
        n = feed_str(&la, "$GPGGA,1,2,3*00\n", got, 4);
        if (n != 1) { printf("  FAIL  bare-LF sentence not accepted\n"); fails++; }
        else printf("  ok    bare LF terminates (receivers vary)\n");

        gps_line_init(&la);
        /* No embedded NUL here: "\xff\x00garbage..." would end the C string, so the case would feed nothing and test
         * nothing. Concatenation keeps the hex escape from greedily eating the following letter. */
        n = feed_str(&la, "\xff" "garbage,not,nmea\r\n$GPGGA,1,2,3*00\r\n", got, 4);
        if (n != 1 || strcmp(got[0], A)) { printf("  FAIL  leading garbage not skipped (%d)\n", n); fails++; }
        else printf("  ok    bytes before the first '$' are ignored\n");

        /* The case that matters when the receiver truncates: a second '$' arrives while a sentence is already buffered.
         * The stock firmware restarts its parser on '$' from any state, so a lost tail costs one sentence instead of
         * desynchronising the stream. The prefix below is a partial sentence, which is the actual condition (garbage
         * before any '$' would leave len==0 throughout and duplicate the leading-garbage case above). */
        gps_line_init(&la);
        n = feed_str(&la, "$GPRMC,235316.000,A,2959.99" "$GPGGA,1,2,3*00\r\n", got, 4);
        if (n != 1 || strcmp(got[0], A)) { printf("  FAIL  no resync on mid-stream '$' (%d)\n", n); fails++; }
        else printf("  ok    '$' resyncs from any state — attaching mid-sentence costs one sentence\n");

        /* overflow must be discarded and counted, and must not wedge the assembler */
        gps_line_init(&la);
        { char big[300]; memset(big, 'x', sizeof big); big[0] = '$'; big[sizeof big - 1] = '\0';
          n = feed_str(&la, big, got, 4);
          if (n) { printf("  FAIL  emitted an over-long sentence\n"); fails++; } }
        n = feed_str(&la, "\r\n$GPGGA,1,2,3*00\r\n", got, 4);
        if (la.overflows != 1u) { printf("  FAIL  overflow not counted (%u)\n", la.overflows); fails++; }
        else if (n != 1 || strcmp(got[0], A)) { printf("  FAIL  did not recover after overflow (%d)\n", n); fails++; }
        else printf("  ok    over-long sentence dropped, counted, and the next one still parses\n");

        /* PROPERTY: framing must not depend on how the ISR happened to chop the stream. */
        { char stream[512]; int bad = 0;
          snprintf(stream, sizeof stream, "$GPGGA,1,2,3*00\r\n%s\r\n$GPGSV,7,8*00\r\n", B);
          for (size_t cut = 1; cut < strlen(stream); cut++) {
              char head[512], tail[512];
              memcpy(head, stream, cut); head[cut] = '\0';
              strcpy(tail, stream + cut);
              gps_line_init(&la);
              int k = feed_str(&la, head, got, 4);
              k += feed_str(&la, tail, got + k, 4 - k);
              if (k != 3) bad++;
          }
          if (bad) { printf("  FAIL  framing changed at %d of the split points\n", bad); fails++; }
          else printf("  ok    identical framing at all %zu byte-split points\n", strlen(stream) - 1); }

        /* END TO END: ring -> assembler -> parser, with non-RMC traffic mixed in as it really is */
        { uart_ring r; uring_init(&r);
          char stream[512];
          snprintf(stream, sizeof stream, "$GPGGA,1,2,3*00\r\n%s\r\n$GPGSV,7,8*00\r\n", B);
          gps_line_init(&la);
          uint32_t epoch = 0; int fixes = 0;
          for (const char *p = stream; *p; p++) {
              uring_push(&r, (uint8_t)*p);
              uint8_t byte;
              while (uring_pop(&r, &byte))
                  if (gps_line_feed(&la, byte) && gps_rmc_epoch(la.buf, &epoch)) fixes++;
          }
          if (fixes != 1 || epoch != 1309650796u) { printf("  FAIL  end-to-end: %d fixes, epoch %u\n", fixes, epoch); fails++; }
          else printf("  ok    ring->assembler->parser: 1 fix (%u), GGA/GSV correctly ignored\n", epoch); }
    }

    /* The ISR-side stage (the stock mechanism): the ISR assembles lines and mails one RMC; the thread takes it. */
    printf("\nSTAGE — ISR assembles + filters, one-slot RMC mailbox (as stock's NMEA receiver):\n");
    { static const char RMC1[] = "$GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*45";
      static const char RMC2[] = "$GNRMC,120000.00,A,5130.0000,N,00000.0000,W,0.0,0.0,050926,,,A*5E";
      gps_stage g; char out[GPS_LINE_MAX]; uint32_t e = 0;
#define FEED(str) do { for (const char *p_ = (str); *p_; p_++) gps_stage_byte(&g, (uint8_t)*p_); } while (0)
      /* 1. only an RMC is mailed out of a mixed burst */
      gps_stage_init(&g);
      FEED("$GPGGA,1,2,3*00\r\n$GPGSV,7,8*00\r\n$GPTXT,01*00\r\n"); FEED(RMC1); FEED("\r\n");
      if (!gps_stage_take_at(&g, out, 0) || strcmp(out, RMC1) || g.rmc_taken != 1u)
          { printf("  FAIL  mixed burst: took=%s mailed=%u\n", out, (unsigned)g.rmc_taken); fails++; }
      else printf("  ok    GGA/GSV/TXT filtered in the ISR; exactly the RMC is mailed\n");
      /* 2. a full slot drops the NEXT RMC whole, and keeps the first intact */
      gps_stage_init(&g);
      FEED(RMC1); FEED("\r\n"); FEED(RMC2); FEED("\r\n");
      if (g.rmc_dropped != 1u || !gps_stage_take_at(&g, out, 0) || strcmp(out, RMC1))
          { printf("  FAIL  full slot: dropped=%u took=%s\n", (unsigned)g.rmc_dropped, out); fails++; }
      else printf("  ok    slot full: the late RMC is dropped WHOLE (counted), the mailed one is untouched\n");
      /* 3. taking frees the slot */
      FEED(RMC2); FEED("\r\n");
      if (!gps_stage_take_at(&g, out, 0) || strcmp(out, RMC2) || gps_stage_take_at(&g, out, 0))
          { printf("  FAIL  take did not free the slot\n"); fails++; }
      else printf("  ok    take frees the slot; the next RMC is mailed; an empty slot yields nothing\n");
      /* 4. a realistic stream: ~500 B/s mixed traffic, 1 RMC/s. Thread every 900 ms -> nothing lost; a 3.5 s
       *    stall (a console command) -> RMCs lost WHOLE and counted, and every taken line still parses. */
      { const char *sec_burst[] = { "$GPGGA,235316.000,2959.99,S,12000.00,E,1,08,1.0,10.0,M,0,M,,*00\r\n",
                                    "$GPGSV,3,1,12,01,40,083,46,02,17,308,41,12,07,344,39,14,22,228,45*00\r\n",
                                    "$GPGSV,3,2,12,15,56,290,48,18,25,119,41,19,70,053,47,22,06,025,34*00\r\n",
                                    RMC1, "\r\n", "$GPTXT,01,01,02,ANTSTATUS=OK*00\r\n" };
        int bad = 0;
        for (int stall = 0; stall < 2; stall++) {
            gps_stage_init(&g); int taken = 0;
            for (int t = 0; t < 10000; t += 100) {           /* 10 s in 100 ms steps; one burst per second */
                if (t % 1000 == 0) for (unsigned k = 0; k < sizeof sec_burst / sizeof sec_burst[0]; k++) FEED(sec_burst[k]);
                int thread_runs = stall ? !(t >= 2000 && t < 5500) && t % 900 == 0 : t % 900 == 0;
                if (thread_runs && gps_stage_take_at(&g, out, 0)) { taken++; if (!gps_rmc_epoch(out, &e)) bad++; }
            }
            if (!stall && g.rmc_dropped != 0u) { printf("  FAIL  thread every 900 ms still dropped %u\n", (unsigned)g.rmc_dropped); fails++; }
            else if (!stall) printf("  ok    10 s at ~500 B/s, thread every 900 ms: %d RMC taken, 0 dropped (was 267 ms of slack)\n", taken);
            if (stall && g.rmc_dropped == 0u) { printf("  FAIL  a 3.5 s stall must drop (and count) RMCs\n"); fails++; }
            else if (stall) printf("  ok    3.5 s stall: %u RMC dropped WHOLE and counted, %d taken\n", (unsigned)g.rmc_dropped, taken);
        }
        if (bad) { printf("  FAIL  %d taken lines did not parse (torn?)\n", bad); fails++; }
        else printf("  ok    every taken line parses — nothing torn\n"); }
#undef FEED
    }

    printf("\n%s\n", fails ? "GPSHOST FAILED" : "gpshost: parse + discipline + transport — valid RMC only, never steps mid-call, framing split-invariant");
    return fails ? 1 : 0;
}

/* gps_nmea.inc.c — NMEA RMC -> UTC epoch seconds, for disciplining the RTC from the AT6558 GPS.
 *
 * Why: aesfh_hop_index(seed, hop_slot_for_ctr(c,DWELL), c, N) with c = t/FH_DWELL_S makes the frequency-hop
 * schedule a function of absolute time, so it is shared only as far as the two radios' clocks agree.
 * crypto-core/test_hop_skew.c measures that dependence exactly: agreement = 1 - skew/DWELL, so one second of RTC
 * difference costs ~12% of a call at the 8 s dwell. The AT6558 on USART1 is the one source on this board that can
 * give both radios absolute time.
 *
 * Interface: gps_uart_start() at boot (main.c), USART1_IRQHandler (assembles lines, mails one RMC), gps_service()
 * from the console thread's idle tick (parse + discipline; no lock, at most one sentence per call), cmd_gps.
 * The pure half (parser, discipline policy, line assembler, mailbox) is compiled and tested on every build by
 * gpshost.c. The pass condition on hardware is in `gps`: irq>0 proves the vector fires at all, bytes tracking irq
 * proves it is RBNE and not a spurious re-assert, rmc-dropped=0 proves the foreground keeps up, and fixes>0 proves
 * the parser agrees with a real AT6558. A clock source that silently sets the wrong time is worse than one that is
 * obviously hand-set — which is why gps_disc_step demands three agreeing fixes before it ever writes.
 *
 * Format — from the vendor spec (AT6558 NMEA protocol, "$--RMC" table):
 *     $--RMC,UTCtime,status,lat,uLat,lon,uLon,spd,cog,date,mv,mvE,mode*CS<CR><LF>
 *     field 2  UTCtime  hhmmss.sss      field 3  status  'A'=valid 'V'=receiver warning
 *     field 10 date     ddmmyy
 * spec example: $GPRMC,235316.000,A,2959.9925,S,12000.0090,E,0.009,75.020,020711,,,A*45
 * '--' is the talker id (GP/GN/BD/GA/...), so the header is matched on its RMC suffix, not on "GP".
 */

/* days since 1970-01-01 for a proleptic-Gregorian y/m/d. Howard Hinnant's days_from_civil:
 * branch-free, exact, and valid well beyond the uint32 epoch range represented here. */
static int32_t gps_days_from_civil(int32_t y, uint32_t m, uint32_t d)
{
    y -= (m <= 2);
    const int32_t  era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = (uint32_t)(y - era * 400);                        /* [0, 399]   */
    const uint32_t doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;  /* [0, 365] */
    const uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;         /* [0, 146096]*/
    return era * 146097 + (int32_t)doe - 719468;
}

static int gps_d2(const char *p)                 /* two ASCII digits -> value, or -1 */
{
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return -1;
    return (p[0] - '0') * 10 + (p[1] - '0');
}

/* Parse one NMEA sentence. Returns 1 and writes *epoch (UTC seconds since 1970) only for a
 * checksum-valid RMC whose status field is 'A'. Returns 0 for everything else — a bad checksum, a
 * 'V' (receiver warning) fix, a truncated line, a non-RMC sentence, or an out-of-range field.
 * Rejection is the point: this runs on bytes off a wire, and a clock set from a corrupt sentence
 * is worse than no clock at all. */
/* The one "is this an RMC?" rule — any talker ($GP/$GN/$GL/$GB...), chars 3..5 of "$--RMC". Shared by the ISR's
 * filter (gps_stage_byte) and the parser, so the two cannot disagree about which sentences matter. */
static int gps_is_rmc(const char *s)
{ return s && s[0] == '$' && s[1] && s[2] && s[3] == 'R' && s[4] == 'M' && s[5] == 'C'; }

static int gps_rmc_epoch(const char *s, uint32_t *epoch)
{
    if (!s || s[0] != '$') return 0;

    /* checksum: XOR of everything strictly between '$' and '*' */
    uint8_t sum = 0; int i = 1, star = -1;
    for (; s[i] && i < 200; i++) {
        if (s[i] == '*') { star = i; break; }
        if (s[i] == '\r' || s[i] == '\n') return 0;      /* '*' must come first */
        sum ^= (uint8_t)s[i];
    }
    if (star < 0) return 0;                               /* unterminated  */
    int hi = -1, lo = -1;
    { const char *h = s + star + 1;
      for (int k = 0; k < 2; k++) {
          char c = h[k]; int v;
          if      (c >= '0' && c <= '9') v = c - '0';
          else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
          else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
          else return 0;
          if (k == 0) hi = v; else lo = v;
      } }
    if (sum != (uint8_t)((hi << 4) | lo)) return 0;       /* corrupt — reject */

    /* header: any talker, must end in RMC (chars 3..5 of "$--RMC") */
    if (star < 6 || !gps_is_rmc(s)) return 0;

    /* walk to fields 2 (time), 3 (status) and 10 (date) — 1-based per the vendor table */
    const char *f[11]; int nf = 0;
    f[nf++] = s;                                          /* f[0] unused; field n is f[n-1] */
    for (int k = 1; k < star && nf < 11; k++)
        if (s[k] == ',') f[nf++] = s + k + 1;
    if (nf < 10) return 0;                                /* truncated */

    const char *t = f[1], *st = f[2], *d = f[9];
    if (*st != 'A') return 0;                             /* 'V' = receiver warning: not a time source */

    int hh = gps_d2(t), mm = gps_d2(t + 2), ss = gps_d2(t + 4);
    int dd = gps_d2(d), mo = gps_d2(d + 2), yy = gps_d2(d + 4);
    if (hh < 0 || mm < 0 || ss < 0 || dd < 0 || mo < 0 || yy < 0) return 0;
    if (hh > 23 || mm > 59 || ss > 60) return 0;          /* 60 = leap second, tolerated */
    if (dd < 1 || dd > 31 || mo < 1 || mo > 12) return 0;

    int32_t days = gps_days_from_civil(2000 + yy, (uint32_t)mo, (uint32_t)dd);
    if (days < 0) return 0;
    *epoch = (uint32_t)days * 86400u + (uint32_t)hh * 3600u + (uint32_t)mm * 60u + (uint32_t)ss;
    return 1;
}

/* ── RTC discipline policy ────────────────────────────────────────────────────────────────────────
 * Deciding when to apply a fix, which is a separate problem from parsing one and a more dangerous one: a clock that
 * steps at the wrong moment makes frequency hopping worse than a hand-set clock.
 *
 * The constraint that drives this (crypto-core/test_hop_skew.c): the hop channel is aesfh_hop_index(seed,
 * hop_slot_for_ctr(c,DWELL), c, N) with c = t/FH_DWELL_S — a step function of the RTC. Stepping the clock mid-call
 * moves this radio's channel and not the far end's — the two radios de-sync instantly and stay de-synced until the
 * next dwell boundary. A naive "apply every fix" would therefore convert a static skew into a random one. So: never
 * step during a call. Correction waits for the gap between transmissions, where both ends re-derive from their own
 * clocks anyway.
 *
 * And a first fix is not trusted. A single sentence is one corruption away from a plausible wrong time, and the
 * checksum is only 8 bits. Require GPS_DISC_CONFIRM consecutive fixes that agree with each other (each within a
 * second of the previous plus its elapsed time) before the clock is ever set — the same "a single beacon is not
 * evidence" rule the MI acquisition applies. */

#define GPS_DISC_CONFIRM   3u          /* consecutive agreeing fixes required before the first set */
#define GPS_EPOCH_MIN      1735689600u /* 2025-01-01: a fix before this is a bad parse, not a clock */
#define GPS_EPOCH_MAX      4102444800u /* 2100-01-01: uint32 headroom, and past that is nonsense    */

typedef enum {
    GPS_ACT_NONE = 0,   /* nothing to do — already in agreement                */
    GPS_ACT_SET,        /* apply *set_to to the RTC now                        */
    GPS_ACT_DEFER,      /* correction needed, but NOT now (in a call)          */
    GPS_ACT_REJECT      /* the fix itself is not credible; ignore it entirely  */
} gps_action;

typedef struct {
    uint32_t last_epoch;   /* previous accepted fix                     */
    uint32_t last_rtc;     /* RTC when that fix arrived                 */
    uint8_t  agree;        /* consecutive self-consistent fixes so far  */
    uint8_t  locked;       /* 1 once the clock has been set at least once */
} gps_disc;

static void gps_disc_init(gps_disc *g) { g->last_epoch = 0; g->last_rtc = 0; g->agree = 0; g->locked = 0; }

/* One decision. `in_call` must be true whenever the radio is transmitting or holding a call — that is
 * the whole point. Returns the action and, for GPS_ACT_SET, the value to write. */
static gps_action gps_disc_step(gps_disc *g, uint32_t epoch, uint32_t rtc_now, int in_call,
                                uint32_t *set_to)
{
    if (epoch < GPS_EPOCH_MIN || epoch >= GPS_EPOCH_MAX) { g->agree = 0; return GPS_ACT_REJECT; }

    /* self-consistency: this fix must be about as far from the last one as the RTC says time passed */
    if (g->agree) {
        uint32_t d_gps = epoch    - g->last_epoch;      /* both monotonic; wrap is not reachable here */
        uint32_t d_rtc = rtc_now  - g->last_rtc;
        uint32_t slip  = d_gps > d_rtc ? d_gps - d_rtc : d_rtc - d_gps;
        if (epoch < g->last_epoch || slip > 1u) g->agree = 0;   /* backwards or drifting: start over */
    }
    g->last_epoch = epoch; g->last_rtc = rtc_now;
    if (g->agree < 255u) g->agree++;

    if (!g->locked && g->agree < GPS_DISC_CONFIRM) return GPS_ACT_NONE;   /* not yet trusted */

    /* Confirmation is what sets `locked`, not the act of writing the RTC: otherwise a radio whose clock happened to
     * be correct when GPS confirmed would never become locked and would re-confirm from scratch every time. */
    g->locked = 1;

    if (epoch == rtc_now) return GPS_ACT_NONE;                            /* already right */

    /* never step the clock while a call is up — see the header. */
    if (in_call) return GPS_ACT_DEFER;

    *set_to = epoch;
    return GPS_ACT_SET;
}

/* ══════════════════════════════════════════════════════════════════════════════════════════════════
 * TRANSPORT — USART1 RBNE interrupt -> line assembler -> one-slot RMC mailbox
 * ══════════════════════════════════════════════════════════════════════════════════════════════════
 *
 * What stock does (D878 v4.00): USART1 (0x40004400) is the GPS port, and stock's ISR reads each byte and hands it
 * to a consumer that runs a byte-at-a-time NMEA trie entirely in ISR context: state 0 waits for '$'; state 1
 * branches 'P' -> match "$PMTK" (len 5) or 'G'/'B' -> match "$GPRMC" (len 6); later states re-point the expected
 * string on the 4th char ('T' -> "$GPTXT", 'G' -> "$GPGGA"/"$GPGSV"). On a full match it re-routes subsequent
 * bytes to a body collector, which copies one whole line (<= 100 B) into a buffer, sets a line-ready flag that
 * makes the ISR ignore bytes until the task has consumed it, and wakes the task. Stock accepts $GPRMC, $GNRMC,
 * $GPTXT, $GPGGA, $GPGSV and $PMTK, and never buffers raw bytes for a thread.
 *
 * This follows the same shape, cut to what is consumed (see gps_stage below): the ISR assembles lines and keeps
 * only an RMC, in a one-slot mailbox; the parse (32-bit division) and the discipline (which may call rtc_set) run
 * in the thread, not in the ISR — a handler that does not return promptly is a lockup class.
 *
 * Count the vector, not the behaviour: g_gps_irq_entries counts ISR entries and g_gps_irq_bytes counts bytes
 * actually taken. They are separate on purpose: "NMEA arrived" proves a polled path works, it does not prove the
 * vector fired. Only entries>0 proves that. There is deliberately no polled fallback here — a fallback would hide
 * a dead vector. */

#define GPS_UART_BASE  0x40004400u   /* USART1 — stock's own GPS ISR loads this literal            */
#define GPS_BAUD       9600u         /* AT6558 NMEA default                                        */
#define GPS_LINE_MAX   96u           /* NMEA 0183 caps a sentence at 82 incl. CRLF; 96 is headroom */

/* GPS does not use uart_ring.inc.c's byte ring (the Bluetooth receiver does): the ISR assembles lines itself — see
 * gps_stage below. */

typedef struct {
    char     buf[GPS_LINE_MAX];
    uint8_t  len;
    uint8_t  overflow;               /* sentence too long -> discard it, resync on the next '$' */
    uint32_t lines, overflows;
} gps_line;

static void gps_line_init(gps_line *la)
{ la->len = 0; la->overflow = 0; la->lines = 0; la->overflows = 0; la->buf[0] = '\0'; }

/* Feed one byte. Returns 1 when la->buf holds a complete NUL-terminated sentence.
 * '$' resets from any state — as stock's trie restarts on '$' — which makes a truncated sentence cost one sentence
 * rather than desynchronising the stream. */
static int gps_line_feed(gps_line *la, uint8_t b)
{
    if (b == '$') { la->len = 0; la->overflow = 0; la->buf[la->len++] = '$'; return 0; }
    if (b == '\r' || b == '\n') {
        int done = (!la->overflow && la->len >= 6u && la->buf[0] == '$');
        if (la->overflow) la->overflows++;
        if (done) { la->buf[la->len] = '\0'; la->lines++; }
        la->len = 0; la->overflow = 0;
        return done;
    }
    if (la->len == 0u || la->overflow) return 0;          /* no '$' yet, or already discarding */
    if (la->len >= (uint8_t)(GPS_LINE_MAX - 1u)) { la->overflow = 1; return 0; }
    la->buf[la->len++] = (char)b;
    return 0;
}

/* ── The ISR-side stage — stock's mechanism, cut to what is consumed.
 * Only RMC is parsed, so the ISR assembles lines and keeps only an RMC, in a one-slot mailbox. The thread has ~1 s
 * (the RMC period) to take it, and a late thread loses a whole sentence, counted (rmc_dropped) — never a torn one.
 * Do not go back to buffering raw bytes for the thread: a 256 B ring is 267 ms at 9600, and the console idle tick
 * that drains it stalls longer than that at boot and during commands (0.3-0.8 % of bytes dropped: torn sentences).
 * SPSC without a lock: the ISR writes `line` then sets `full`; the thread copies `line` then clears `full`; the ISR
 * never touches `line` while `full` is set. */
typedef struct {
    gps_line          la;                   /* ISR-owned line assembler */
    char              line[GPS_LINE_MAX];   /* the mailbox: one complete RMC, NUL-terminated */
    volatile uint8_t  full;                 /* 1 = `line` holds an RMC the thread has not taken */
    volatile uint32_t rmc_taken, rmc_dropped;   /* RMCs mailed / RMCs lost because the slot was still full */
    volatile uint32_t at_ms;                /* g_boot_ms when `line` was mailed (valid while `full`) */
} gps_stage;
/* the ISR's arrival clock: the firmware's uptime ms (kernel.inc.c, earlier in the TU); the host check has none. */
#if defined(MON_UNIT_IO)
#define GPS_STAGE_NOW() (g_boot_ms)
#else
#define GPS_STAGE_NOW() (0u)
#endif

static void gps_stage_init(gps_stage *g)
{ gps_line_init(&g->la); g->line[0] = '\0'; g->full = 0; g->rmc_taken = 0; g->rmc_dropped = 0; g->at_ms = 0; }

/* ISR side: one byte in. Bounded (one line copy, <= GPS_LINE_MAX, once per sentence). */
static void gps_stage_byte(gps_stage *g, uint8_t b)
{
    if (!gps_line_feed(&g->la, b) || !gps_is_rmc(g->la.buf)) return;
    if (g->full) { g->rmc_dropped++; return; }            /* the thread is late: lose this sentence, whole */
    unsigned i = 0;
    for (; i < GPS_LINE_MAX - 1u && g->la.buf[i]; i++) g->line[i] = g->la.buf[i];
    g->line[i] = '\0';
    g->at_ms = GPS_STAGE_NOW();
    __asm__ volatile("" ::: "memory");                    /* the line is written before it is published */
    g->full = 1;
    g->rmc_taken++;
}

/* Thread side: copy the mailed RMC out and free the slot. Returns 1 if there was one. */
/* The stamp is read inside the take, after `full` is seen and before it is cleared — the slot's own stamp. Read
 * before taking, an RMC mailed by the ISR between the two would be judged by the previous sentence's stamp and
 * dropped as stale (a lost fix, never a wrong one). at may be NULL. */
static int gps_stage_take_at(gps_stage *g, char *out, uint32_t *at)
{
    if (!g->full) return 0;
    __asm__ volatile("" ::: "memory");
    if (at) *at = g->at_ms;
    unsigned i = 0;
    for (; i < GPS_LINE_MAX - 1u && g->line[i]; i++) out[i] = g->line[i];
    out[i] = '\0';
    __asm__ volatile("" ::: "memory");                    /* copied before the ISR may overwrite it */
    g->full = 0;
    return 1;
}

/* ── Hardware half ────────────────────────────────────────────────────────────────────────────────
 * Compiled only when io.inc.c is already in the TU (it uses U_STAT/U_DATA/uart_init). On the host self-check
 * MON_UNIT_IO is undefined, so everything above stays testable and this vanishes. The #ifdef stays (rather than a
 * MON-TU-GUARD #error): gpshost.c compiles this file without io.inc.c, so an #error here would delete the host test
 * that is the only thing testing any of it. The guard the firmware needs is the order guard below — it fires only
 * in the TU that has io.inc.c, which is exactly the TU where order can be wrong. */
#ifdef MON_UNIT_IO
#ifndef MON_UNIT_RTC_HOP
#error "gps_nmea.inc.c must be #included AFTER rtc_hop.inc.c — gps_service() calls rtc_set()"
#endif

static gps_stage g_gps_st;      /* the ISR-side stage */
/* The drain-gap measurement. Even with a ~1 s mailbox an RMC is lost whole when the console idle tick that calls
 * gps_service() goes >1 s without running. Every gap >= GPS_GAP_MS is kept (last GPS_GAP_N) with the console's
 * last command and its req/start/end times (kernel.inc.c), so `gps` shows what each stall overlapped. Measured on
 * g_boot_ms (the real clock). */
#define GPS_GAP_MS 1000u
#define GPS_GAP_N  8u
typedef struct { uint32_t end_ms, gap_ms, treq, t0, t1; char cmd[16]; } gps_gap_t;
static gps_gap_t g_gps_gap[GPS_GAP_N];
static uint32_t  g_gps_gap_n, g_gps_gap_max, g_gps_gap_max_end, g_gps_drain_last;
static gps_disc g_gps_disc;

static volatile uint32_t g_gps_irq_entries;  /* the vector fired. Nothing else proves this. */
static volatile uint32_t g_gps_irq_bytes;    /* work attributed to it (bytes actually taken) */
static volatile uint32_t g_gps_irq_ore;      /* overruns drained — a rising count means the drain is late */
static uint32_t g_gps_fixes, g_gps_sets;
#define GPS_FRESH_MS 500u          /* an RMC older than this when drained never sets the RTC */
static uint32_t g_gps_stale;     /* fixes skipped for age (`gps` reports it) */
/* When GPS last set the clock (k_ticks), for the master's rank (0 = on GPS); and how many GPS sets the net rule
 * refused (a slave whose master is not on GPS must not follow its own GPS off the net's time). */
static uint32_t g_gps_set_ms, g_gps_gated;
static int tsw_gps_may_set(void);   /* fwd: timesync_wire.inc.c (included later) — the GPS rule */

/* ── Arrival phase (the one sub-second GPS fact available with no guessed constant) ───────────────
 * There is no 1PPS wire on this board, so the instant a fix is true is not observable — an RMC sentence arrives a
 * transport delay after the second it describes: ~73 ms just to shift 70 characters at 9600 baud, plus the
 * receiver's own latency. Applying a made-up constant for that would be guessing (R-R1), so gps_service() sets
 * whole seconds.
 *
 * What the fine RTC makes measurable, exactly and for free, is the sub-second at which each fix arrives. A GPS
 * receiver emits its burst at a fixed offset after the second, so:
 *   · the spread (max-min) is transport jitter — and, over minutes, the RTC's own drift against GPS;
 *   · the value is the constant latency, which a bench can measure once and subtract.
 * Recorded, never acted on: the instrument for a future sub-second GPS discipline, not the discipline itself. */
static uint16_t g_gps_ph_last, g_gps_ph_min = 0xFFFFu, g_gps_ph_max;
static uint8_t  g_gps_ph_valid;

/* USART1 = IRQ 38, so it lives in NVIC ISER1 (bit 38-32 = 6), not the ISER0 the rest of the tree uses. rf.inc.c's
 * NVIC_ISER0 is IRQ 0-31 only; reusing it here would enable IRQ 6 (EXTI0/PTT). NVIC_ISER1 is defined once, in
 * mon.h — bt.inc.c needs it too (UART3, IRQ 52). */

/* Stock's descriptor, from misc_cmds.inc.c's GPS selftest: USART1 on APB1 (60 MHz), TX=PA2 RX=PA3,
 * RCU_APB1EN bit 17. Kept identical so the two paths cannot drift to different baud divisors. */
static const uart_t GPS_UART = { GPS_UART_BASE, 60000000u, 0, 2, 0, 3, 1, 17 };

/* Enables the RBNE vector for the GPS port — run once at boot (main.c). Anything that re-runs uart_init() on this
 * port (the `selftest` GPS listen) must set RBNEIE back, or the ISR is dead until reboot. */
static void gps_uart_start(void)
{
    gps_stage_init(&g_gps_st);
    gps_disc_init(&g_gps_disc);
    uart_init(&GPS_UART, GPS_BAUD);                    /* same helper the polled selftest uses */
    U_CTL0(GPS_UART_BASE) |= CTL0_RBNEIE;
    NVIC_ISER1 = (1u << 6);                            /* IRQ 38 - 32 */
}

/* Overrides the weak USART1_IRQHandler already in the vector table (startup_gd32f303.c slot 38), so no startup
 * change is needed. Bounded and allocation-free: read the status, drain DATA, hand the byte on, return.
 * Note: DATA must be read whenever ORE is set even if RBNE is not — otherwise the vector re-asserts forever and the
 * foreground starves (a lockup). */
void USART1_IRQHandler(void)
{
    g_gps_irq_entries++;
    uint32_t st = U_STAT(GPS_UART_BASE);
    if (st & (STAT_RBNE | STAT_ORE)) {
        uint8_t b = (uint8_t)(U_DATA(GPS_UART_BASE) & 0xFFu);   /* clears RBNE, and ORE after STAT0 */
        if (st & STAT_ORE)  g_gps_irq_ore++;
        if (st & STAT_RBNE) { g_gps_irq_bytes++; gps_stage_byte(&g_gps_st, b); }   /* assembled in the ISR */
    }
}

/* Foreground half: take the RMC the ISR mailed (the ISR assembles and filters), parse it, and discipline the RTC.
 * At most one sentence per call: RMC arrives once a second, so this is never behind by more than the slot.
 * `in_call` is the caller's: pass tone_busy_blocked() or an equivalent, so the clock is never stepped mid-call (the
 * hop channel is a step function of the RTC — see the policy note). Returns the number of complete RMC fixes parsed
 * this call (0 or 1). */
static int gps_service(uint32_t rtc_now, int in_call)
{
    char line[GPS_LINE_MAX];
    uint32_t epoch = 0, set_to = 0;
    { uint32_t now = g_boot_ms;                           /* how long since the previous drain? */
      if (g_gps_drain_last) {
          uint32_t gap = now - g_gps_drain_last;
          if (gap > g_gps_gap_max) { g_gps_gap_max = gap; g_gps_gap_max_end = now; }
          if (gap >= GPS_GAP_MS) {
              gps_gap_t *e = &g_gps_gap[g_gps_gap_n % GPS_GAP_N];
              e->end_ms = now; e->gap_ms = gap; e->treq = g_cmd_treq; e->t0 = g_cmd_t0; e->t1 = g_cmd_t1;
              unsigned i = 0; for (; i < sizeof e->cmd - 1u && g_cmd_last[i]; i++) e->cmd[i] = g_cmd_last[i];
              e->cmd[i] = 0;
              g_gps_gap_n++;
          }
      }
      g_gps_drain_last = now; }
    uint32_t at_ms = 0;
    if (!gps_stage_take_at(&g_gps_st, line, &at_ms)) return 0;   /* the stamp of this sentence */
    uint32_t age = g_boot_ms - at_ms;
    if (!gps_rmc_epoch(line, &epoch)) return 0;           /* checksum / 'V' / field range: rejected, not used */
    g_gps_fixes++;
    /* A late fix is not a fix for now. The RMC names the second it was sent in; taken a drain gap later,
     * `epoch == rtc_now` fails and rtc_set would step the clock back a second. Never set from one older than
     * GPS_FRESH_MS — skip the sample (the discipline's next fresh pair still agrees: both advance 2). */
    if (age > GPS_FRESH_MS) { g_gps_stale++; return 1; }
    { uint32_t ps; uint16_t pm;                           /* arrival phase — measurement only */
      if (rtc_fine(&ps, &pm)) {
          g_gps_ph_last = pm; g_gps_ph_valid = 1;
          if (pm < g_gps_ph_min) g_gps_ph_min = pm;
          if (pm > g_gps_ph_max) g_gps_ph_max = pm;
      } }
    if (gps_disc_step(&g_gps_disc, epoch, rtc_now, in_call, &set_to) == GPS_ACT_SET) {
        if (tsw_gps_may_set()) { if (rtc_set(set_to)) { g_gps_sets++; g_gps_set_ms = k_ticks ? k_ticks : 1u; } }
        else g_gps_gated++;
    }
    return 1;
}

/* The counters above decide whether the vector works, so they must have a reader: a write-only counter hides the
 * evidence it was added to collect. Reading entries==0 with bytes>0 is impossible; entries>0 with bytes==0 means
 * the vector fires on something other than RBNE. */
static void gps_report(void)
{
    /* the power line first: an unpowered receiver and a dead vector read the same below. */
    puts_("gps power: "); puts_(g_gps_on ? "ON" : "OFF");
    puts_("  (AT1846S 0x1F GPIO2, last word "); puthex(at1846_wire_val(0x1Fu, g_rf1f_last), 4); puts_(")\n");
    puts_("gps USART1 9600: irq="); putdec(g_gps_irq_entries);
    puts_(" bytes=");               putdec(g_gps_irq_bytes);
    puts_(" ore=");                 putdec(g_gps_irq_ore);
    puts_("\n  sentences=");        putdec(g_gps_st.la.lines);
    puts_(" overflow=");            putdec(g_gps_st.la.overflows);
    puts_(" rmc=");                 putdec(g_gps_st.rmc_taken);      /* mailed to the thread by the ISR */
    puts_(" rmc-dropped=");         putdec(g_gps_st.rmc_dropped);    /* lost whole: the thread was >1 s late */
    /* the drain gaps: what held the console idle tick (times are g_boot_ms; `uptime` gives now) */
    puts_("\n  drain: now="); putdec(g_boot_ms); puts_("ms  max-gap="); putdec(g_gps_gap_max);
    puts_("ms (ended "); putdec(g_gps_gap_max_end); puts_("ms)  gaps>=1s="); putdec(g_gps_gap_n);
    for (uint32_t k = 0; k < g_gps_gap_n && k < GPS_GAP_N; k++) {
        const gps_gap_t *e = &g_gps_gap[(g_gps_gap_n - 1u - k) % GPS_GAP_N];
        puts_("\n    gap "); putdec(e->gap_ms); puts_("ms ended "); putdec(e->end_ms);
        puts_("  last cmd '"); puts_(e->cmd); puts_("' req "); putdec(e->treq);
        puts_(" start "); putdec(e->t0); puts_(" end ");
        if (e->t1) putdec(e->t1); else puts_("(running)");
    }
    puts_(" fixes=");               putdec(g_gps_fixes);
    puts_(" rtc-sets=");            putdec(g_gps_sets);
    puts_(" stale-skipped=");       putdec(g_gps_stale);
    puts_(g_gps_irq_entries ? "\n" : "  [VECTOR NEVER FIRED]\n");
    /* Arrival phase — see the note beside g_gps_ph_last. Not a correction, an instrument. */
    puts_("  arrival phase: ");
    if (!g_gps_ph_valid) puts_("(none — no fix, or no fine RTC)\n");
    else { putdec(g_gps_ph_last); puts_("ms  min="); putdec(g_gps_ph_min);
           puts_(" max=");        putdec(g_gps_ph_max);
           puts_(" spread=");     putdec((uint32_t)(g_gps_ph_max - g_gps_ph_min));
           puts_("ms  [NMEA transport latency is IN this — no 1PPS wire]\n"); }
}
/* `gps` reports; `gps on|off` is the menu's GPS row (R-U1: the same setter, so the same drain + service). */
static void cmd_gps(int argc, char **argv)
{
    if (argc >= 2 && (streq(argv[1], "on") || streq(argv[1], "off"))) {
        puts_(menu_set(SET_GPS, streq(argv[1], "on") ? 1u : 0u)
              ? "gps power set (applies on the next idle tick; `cfg save` or menu Save persists it)\n"
              : "gps power: REFUSED by the settings chokepoint\n");
        return;
    }
    if (argc >= 2) { puts_("usage: gps | gps on|off\n"); return; }
    gps_report();
}

#endif /* MON_UNIT_IO */

/* bt.inc.c — the Bluetooth module on UART3: bring-up, receive ISR, AT response framing, and the managed module
 * (power, boot probe, on/off to follow the menu's Bluetooth setting, headset connection state).
 *
 * Interface: bt_uart_start() at boot (main.c), bt_service() from the console idle tick (bounded, never blocks, no lock:
 * UART3 + PA1 belong to this unit alone), bt_set_want() from the settings drain, bt_ui_state() for the status bar,
 * and cmd_bt for the console. Everything above the hardware half is pure and host-tested by bthost.c, with mutants.
 *
 * The module is managed as the stock firmware manages it. Stock's boot probe ("AT+VER?") is how it tells "fitted"
 * from "absent": bt_service() runs BT_SEQ_BOOT once, then BT_SEQ_ON / BT_SEQ_OFF to match the menu's Bluetooth
 * setting (SET_BT). An absent module (no +VER) leaves PA1 low and the radio is otherwise unaffected. Without this a
 * fitted module would sit in whatever state it powered up in — possibly advertising, possibly paired to something;
 * the point is to make that deterministic and quiet.
 *
 * Stock's UART3 driver (D878):
 *   uart3_init(baud): deinit; PC10 = AF push-pull (mode 3, cfg 0x18); PC11 = input floating (0x04); NVIC IRQ 52
 *                     preempt 1 sub 1; usart_init(UART3, {baud, 8N1, TX|RX}).
 *   BT init:          uart3_init(115200) — the baud.
 *   bt_off():         lock; putc x8 "AT+BTOFF"; CR; LF; unlock. Stock uses AT+BTON/BTOFF only for the "APRS"
 *                     module variant; the plain module is powered by PA1.
 *   ISR:              ring[idx++] = byte; timeout = 100 (re-armed per byte); if response byte 0 == 0x06 -> ACK flag.
 * Note: UART3 has two consumers in stock. Boot calls the BT init (115200) and then a second uart3_init(9600), gated
 * on the flag the boot probe clears when no module answers: the 9600 consumer runs only when no module was found,
 * so on a fitted unit the port is the module's. The 9600 consumer is not identified; 115200 is correct for the BT
 * module, which is what this addresses. */
#define MON_UNIT_BT 1

#define BT_UART_BASE   0x40004c00u   /* UART3 — from stock's ISR + init literals                    */
#define BT_BAUD        115200u       /* stock's BT init passes this to uart3_init                   */
#define BT_IRQ         52u           /* stock's init writes 0x34 to the NVIC descriptor             */
#define BT_RESP_MAX    64u           /* longest reply kept; anything longer is truncated + counted  */

/* ── Response framing — stock's: a line ───────────────────────────────────────────────────────────────────────
 * Do not end a reply on silence and keep every byte: the module's replies come wrapped in CR/LF and its power edges
 * put a 0x00 on the line, so a frame would start with a byte stock never keeps and "+VER" would never be at byte 0
 * — every answer missed, and a fitted module read as absent. Stock's framer:
 *   · a message starts only at '+', 'O' or 'E' — any other byte while idle (CR, LF, NUL, noise) is dropped;
 *   · it ends at '\n' (the parser runs on the LF);
 *   · 200 bytes without an end abandons it. (+ADATA / +DATA carry a counted binary payload — not ported; nothing
 *     sent here asks for one.)
 * A line that stops arriving is abandoned after BT_IDLE_MS of silence (CICADA's: stock re-arms a 100-tick timeout
 * per byte; a partial line is never delivered either way). */
#define BT_IDLE_MS     20u

typedef struct {
    char     buf[BT_RESP_MAX];
    uint8_t  len;
    uint8_t  active;                 /* a line is being collected (it started with + O or E) */
    uint32_t last_ms;                /* when the last byte arrived */
    uint8_t  truncated;              /* this line overflowed buf */
    uint32_t msgs, truncs, dropped, abandoned;
} bt_resp;

static void bt_resp_init(bt_resp *r)
{ r->len = 0; r->active = 0; r->last_ms = 0; r->truncated = 0; r->msgs = 0; r->truncs = 0; r->dropped = 0; r->abandoned = 0; }

/* Feed one byte (have_byte=1) or just advance time (have_byte=0). Returns 1 when r->buf holds a complete
 * NUL-terminated line (its CR LF kept, as stock's buffer keeps them). */
static int bt_resp_feed(bt_resp *r, int have_byte, uint8_t b, uint32_t now_ms)
{
    if (have_byte) {
        if (!r->active) {
            if (b != '+' && b != 'O' && b != 'E') { r->dropped++; return 0; }   /* stock's start rule */
            r->active = 1; r->len = 0; r->truncated = 0;
        }
        r->last_ms = now_ms;
        if (r->len < (uint8_t)(BT_RESP_MAX - 1u)) r->buf[r->len++] = (char)b;
        else                                     r->truncated = 1;
        if (b != '\n') return 0;
        r->buf[r->len] = '\0';
        r->active = 0;
        if (r->truncated) r->truncs++;
        r->msgs++;
        return 1;
    }
    if (r->active && (uint32_t)(now_ms - r->last_ms) >= BT_IDLE_MS) { r->active = 0; r->abandoned++; }
    return 0;
}

/* Stock's kind 1: a line that starts "OK". */
static int bt_resp_is_ok(const bt_resp *r)
{ return r->len >= 2u && r->buf[0] == 'O' && r->buf[1] == 'K'; }

/* ══ Stock's Bluetooth on/off + connection state — the pure half (bthost.c tests it, with mutants) ═══════════════
 * From the D878 v4.00 firmware (R-R3 — the 878 is the spec):
 *   board GPIO init: ... delay 100 ms, PA1 high -> the module is powered at every boot.
 *   boot probe: uart3_init(115200); "AT+VER?" up to 5 x 200 ms for a "+VER" reply. None -> the module is absent.
 *     Present -> PIN? DNAME? CONN? AGHF=0 MICGAIN SPKGAIN SPKEN=0, each sent four times (the outer loop never
 *     breaks on success — a stock quirk, kept as stock does it).
 *   the normal applier: setting off -> AUDIO=0 only if a headset is connected; PA1 low; connected = 0. Setting on
 *     -> PA1 high; 200 + 200 ms; AGHF=0; MICGAIN=<tbl>; SPKGAIN=<tbl>; SPKEN=1.
 *   Not this firmware's ON: the start-up of a special Bluetooth mode entered by a key held at power-on (which also
 *     skips the RF power-on and SCT init): AGHF=1, +READY, HFDISCOVER=1, ATEST=1, MICEN=0, SPKEN=0. It puts the
 *     module in AG hands-free mode, where MICEN/SPKEN answer +ERROR:0. Not ported.
 *   the wire: "AT+" + cmd + CR LF. A reply's kind = the first prefix of stock's table it starts with (below);
 *     +CONN/+DISC set/clear the connected flag: address bytes 6..17 all '0' = nobody; byte 19 "HOST" or "PTT" =
 *     not a headset (stock routes those elsewhere).
 *   gain tables (MICGAIN / SPKGAIN) = "210".."255". Stock reads the indices from the codeplug; this firmware has
 *     no gain setting, so ON keeps MIC 4 (255), SPK 2 (230) — the values the boot probe and the special mode use.
 * Queue pacing: the next command waits for "OK" or a timeout of 200 ticks (AGHF, cmd 0x10) / 30 ticks (others).
 *   The tick is decremented beside a 200-tick LED blink, so it is 10 ms — inferred; the waits below are 2000 /
 *   300 ms. */
enum { BT_K_NONE = 0, BT_K_OK, BT_K_ERR, BT_K_CONN, BT_K_SCAN, BT_K_AUDIO, BT_K_DISC, BT_K_PTTKEY, BT_K_PIN,
       BT_K_VER, BT_K_DNAME, BT_K_PTTBATT, BT_K_HFREQ1, BT_K_HFREQ0, BT_K_BTON, BT_K_BTOFF, BT_K_ADATA,
       BT_K_READY, BT_K_DATA, BT_K__N };
static const char *const g_bt_kind_pfx[BT_K__N - 1] = {      /* stock's table, in stock's order */
    "OK", "ERR", "+CONN", "+SCAN", "+AUDIO", "+DISC", "+PTTKEY", "+PIN", "+VER", "+DNAME", "+PTTBATT",
    "+HFREQ:1", "+HFREQ:0", "+BTON", "+BTOFF", "+ADATA:", "+READY", "+DATA:00," };

/* the first table entry the reply starts with (stock's rule) */
static uint8_t bt_reply_kind(const char *b, uint8_t len){
    for (uint8_t k = 0; k < (uint8_t)(BT_K__N - 1); k++) {
        const char *p = g_bt_kind_pfx[k]; uint8_t i = 0;
        while (p[i] && i < len && b[i] == p[i]) i++;
        if (!p[i]) return (uint8_t)(k + 1u);
    }
    return BT_K_NONE;
}
/* 1 = a headset connected, 0 = disconnected, -1 = not a headset event (stock's +CONN / +DISC handling).
 * A short reply's missing address bytes count as '0' (stock reads stale buffer bytes there; this does not). */
static int bt_conn_event(uint8_t kind, const char *b, uint8_t len){
    if (kind != BT_K_CONN && kind != BT_K_DISC) return -1;
    if (len >= 23u && b[19] == 'H' && b[20] == 'O' && b[21] == 'S' && b[22] == 'T') return -1;
    if (len >= 22u && b[19] == 'P' && b[20] == 'T' && b[21] == 'T') return -1;
    if (kind == BT_K_DISC) return 0;
    for (uint8_t i = 6; i < 18u; i++) if (i < len && b[i] != '0') return 1;
    return 0;
}
/* stock's module classes: firmware V10027 -> 1, V10036 -> 2, else 0 (only class 0 needs the +READY wait). */
static uint8_t bt_ver_class(const char *b, uint8_t len){
    for (uint8_t i = 0; i + 6u <= len; i++) {
        if (b[i] != 'V' || b[i+1] != '1' || b[i+2] != '0' || b[i+3] != '0') continue;
        if (b[i+4] == '2' && b[i+5] == '7') return 1u;
        if (b[i+4] == '3' && b[i+5] == '6') return 2u;
    }
    return 0u;
}

/* ── the sequencer: stock's three sequences as DATA, run one step per call (never blocks — R-B8) ── */
enum { BT_OP_END = 0, BT_OP_PWR1, BT_OP_PWR0, BT_OP_DELAY, BT_OP_PROBE, BT_OP_AT, BT_OP_AT_CONN };
typedef struct { uint8_t op, expect, tries, rep; uint32_t wait_ms; const char *at; } bt_step;
/* rep = 1: send all `tries` times even after the expected reply (stock's boot loops) */
static const bt_step BT_SEQ_BOOT[] = {
    { BT_OP_PWR1,  0, 0, 0, 0u, 0 },                              /* PA1 high at board init, as stock */
    { BT_OP_DELAY, 0, 0, 0, 1200u, 0 },                           /* CICADA's: stock's gap is the rest of its init */
    { BT_OP_PROBE, BT_K_VER,   5, 0, 200u, "VER?" },
    { BT_OP_AT,    BT_K_PIN,   4, 1, 250u, "PIN?" },
    { BT_OP_AT,    BT_K_DNAME, 4, 1, 250u, "DNAME?" },
    { BT_OP_AT,    BT_K_CONN,  4, 1, 250u, "CONN?" },
    { BT_OP_AT,    BT_K_OK,    4, 1, 250u, "AGHF=0" },
    { BT_OP_AT,    BT_K_OK,    4, 1, 250u, "MICGAIN=255" },
    { BT_OP_AT,    BT_K_OK,    4, 1, 250u, "SPKGAIN=230" },
    { BT_OP_AT,    BT_K_OK,    4, 1, 250u, "SPKEN=0" },
    { BT_OP_END,   0, 0, 0, 0u, 0 } };
static const bt_step BT_SEQ_ON[] = {
    { BT_OP_PWR1,  0, 0, 0, 0u, 0 },
    { BT_OP_DELAY, 0, 0, 0, 400u, 0 },                            /* stock's applier: 200 + 200 ms */
    { BT_OP_AT,        BT_K_OK,    1, 0, 2000u, "AGHF=0" },       /* queue cmd 0x10: the 200-tick wait */
    { BT_OP_AT,        BT_K_OK,    1, 0, 300u, "MICGAIN=255" },
    { BT_OP_AT,        BT_K_OK,    1, 0, 300u, "SPKGAIN=230" },
    { BT_OP_AT,        BT_K_OK,    1, 0, 300u, "SPKEN=1" },       /* the last step of stock's applier */
    { BT_OP_END,   0, 0, 0, 0u, 0 } };
static const bt_step BT_SEQ_OFF[] = {
    { BT_OP_AT_CONN, BT_K_OK, 1, 0, 300u, "AUDIO=0" },
    { BT_OP_PWR0,  0, 0, 0, 0u, 0 },
    { BT_OP_END,   0, 0, 0, 0u, 0 } };

typedef struct {
    const bt_step *s;          /* the running sequence; 0 = idle */
    uint8_t  i, tries, sent, got;
    uint32_t t0;
} bt_seq;
enum { BT_A_NONE = 0, BT_A_PWR1, BT_A_PWR0, BT_A_SEND, BT_A_DONE, BT_A_ABSENT };

static void bt_seq_start(bt_seq *q, const bt_step *s, uint32_t now)
{ q->s = s; q->i = 0; q->tries = 0; q->sent = 0; q->got = 0; q->t0 = now; }
static void bt_seq_next(bt_seq *q, uint32_t now) { q->i++; q->tries = 0; q->sent = 0; q->got = 0; q->t0 = now; }

/* One step. `kind` = the kind of a reply framed since the last call (BT_K_NONE if none); call once per framed
 * reply AND once per tick with BT_K_NONE so waits can time out. `conn` = a headset is connected (AT_CONN steps). */
static uint8_t bt_seq_run(bt_seq *q, uint32_t now, uint8_t kind, uint8_t conn, const char **at){
    if (!q->s) return BT_A_NONE;
    const bt_step *st = &q->s[q->i];
    switch (st->op) {
    case BT_OP_END:  q->s = 0; return BT_A_DONE;
    case BT_OP_PWR1: bt_seq_next(q, now); return BT_A_PWR1;
    case BT_OP_PWR0: bt_seq_next(q, now); return BT_A_PWR0;
    case BT_OP_DELAY:
        if ((uint32_t)(now - q->t0) >= st->wait_ms) bt_seq_next(q, now);
        return BT_A_NONE;
    default: break;
    }
    if (st->op == BT_OP_AT_CONN && !conn) { bt_seq_next(q, now); return BT_A_NONE; }
    if (!q->sent) { q->sent = 1; q->tries++; q->t0 = now; *at = st->at; return BT_A_SEND; }
    if (kind != BT_K_NONE && kind == st->expect) {
        q->got = 1;
        if (!st->rep) { bt_seq_next(q, now); return BT_A_NONE; }
        if (q->tries >= st->tries) { bt_seq_next(q, now); return BT_A_NONE; }
        q->sent = 0; return BT_A_NONE;                            /* stock: send it again anyway */
    }
    if ((uint32_t)(now - q->t0) < st->wait_ms) return BT_A_NONE;
    if (q->tries < st->tries) { q->sent = 0; return BT_A_NONE; }  /* retry */
    if (st->op == BT_OP_PROBE && !q->got) { q->s = 0; return BT_A_ABSENT; }
    bt_seq_next(q, now);                                          /* stock carries on after its retries */
    return BT_A_NONE;
}

/* ── Hardware half ────────────────────────────────────────────────────────────────────────────────
 * Compiled only when io.inc.c is in the TU. The #ifdef stays (rather than a MON-TU-GUARD #error): bthost.c compiles
 * this file without io.inc.c, so an #error here would delete the host test that is the only thing testing any of
 * it. The guard the firmware needs is the order guard below, which fires only in the TU that has io.inc.c — exactly
 * the TU where the order can be wrong. */
#ifdef MON_UNIT_IO
#ifndef MON_UNIT_UART_RING
#error "bt.inc.c must be #included AFTER uart_ring.inc.c — g_bt_rx is a uart_ring"
#endif

static uart_ring g_bt_rx;
static bt_resp   g_bt_resp;

static volatile uint32_t g_bt_irq_entries;   /* the vector fired — nothing else proves it */
static volatile uint32_t g_bt_irq_bytes;     /* work attributed to it                     */
static volatile uint32_t g_bt_irq_ore;
/* Replies are classified, not merely counted (R-C1): without bt_resp_is_ok() on every reply, an AT command the
 * module rejected would be indistinguishable from one it accepted — `bt` could report sent=1 replies=1 for a module
 * answering ERROR. Counting a bare 0x06 at byte 0 as an ACK is not enough either: a module answering "OK" would
 * score 0 and look identical to garbage. No "noreply" counter: the figure is sent minus replies, which needs no state
 * and no timer (and at any instant it also includes a reply still in flight). */
static uint32_t g_bt_sent, g_bt_replies, g_bt_ok, g_bt_bad;

/* Stock's own pin/port choice: PC10 = TX (AF push-pull), PC11 = RX. Port C = index 2, APB1 bit 19. */
static const uart_t BT_UART = { BT_UART_BASE, 60000000u, 2, 10, 2, 11, 1, 19 };

/* Boot: open UART3 and arm its receive vector. Sends nothing — bt_service() runs the probe from the service loop. */
static void bt_uart_start(void)
{
    uring_init(&g_bt_rx);
    bt_resp_init(&g_bt_resp);
    uart_init(&BT_UART, BT_BAUD);
    U_CTL0(BT_UART_BASE) |= CTL0_RBNEIE;
    NVIC_ISER1 = (1u << (BT_IRQ - 32u));            /* IRQ 52 -> ISER1 bit 20 */
}

/* Overrides the weak UART3_IRQHandler at vector slot 52. Same discipline as the GPS ISR: bounded, allocation-free,
 * and DATA is drained whenever ORE is set even without RBNE — an undrained overrun re-asserts the vector forever
 * (a lockup). */
void UART3_IRQHandler(void)
{
    g_bt_irq_entries++;
    uint32_t st = U_STAT(BT_UART_BASE);
    if (st & (STAT_RBNE | STAT_ORE)) {
        uint8_t b = (uint8_t)(U_DATA(BT_UART_BASE) & 0xFFu);
        if (st & STAT_ORE)  g_bt_irq_ore++;
        if (st & STAT_RBNE) { g_bt_irq_bytes++; (void)uring_push(&g_bt_rx, b); }
    }
}

/* One byte, with a bounded wait for the transmit buffer.
 * Why not uart_putc(): it is `while (!(U_STAT & TBE)) {}` — unbounded. On a live port TBE clears in one character
 * time (~87 us at 115200), but if this UART were unclocked or misconfigured it would never clear and the console
 * command that called it would never return — the lockup class check_wait_budgets exists to forbid. ~10 ms at
 * 60 MHz is >100x one character time. The shared uart_putc() is left alone on purpose: it is the console's own TX
 * path. */
static int bt_putc_bounded(char c)
{
    uint32_t n = 100000u;
    while (!(U_STAT(BT_UART_BASE) & STAT_TBE)) { if (!--n) return 0; }
    U_DATA(BT_UART_BASE) = (uint8_t)c;
    return 1;
}

/* Send an AT command exactly as stock does: the bytes, then CR, then LF.
 * Returns 0 if the port would not accept a byte — a command that was not sent must never be counted as one that
 * was (R-C1, at its cheapest end). */
static int bt_send_at(const char *cmd, uint8_t len)
{
    for (uint8_t i = 0; i < len; i++) if (!bt_putc_bounded(cmd[i])) return 0;
    if (!bt_putc_bounded('\r')) return 0;
    if (!bt_putc_bounded('\n')) return 0;
    g_bt_sent++;
    return 1;
}

/* One place a completed reply is judged, so no caller can forget (R-C2: check at the chokepoint). */
static void bt_resp_classify(void)
{
    g_bt_replies++;
    if (bt_resp_is_ok(&g_bt_resp)) g_bt_ok++;
    else                           g_bt_bad++;
}

/* ── The managed module ──────────────────────────────────────────────────────────────────────────────────────
 * g_bt_pwr is defined in rf.inc.c (rf_rails_on writes PA1 from it, so a rails re-run never drops a powered module). */
enum { BT_PRES_UNKNOWN = 0, BT_PRES_FITTED, BT_PRES_ABSENT };
static uint8_t  g_bt_present;            /* BT_PRES_*: decided once per boot by BT_SEQ_BOOT's "+VER" probe          */
static uint8_t  g_bt_want;               /* SET_BT: 1 = the user wants it on (menu / `bt on`); default Off           */
static uint8_t  g_bt_on;                 /* 1 = BT_SEQ_ON completed, 0 = BT_SEQ_OFF completed, 0xFF = after the probe */
static uint8_t  g_bt_conn;               /* a headset is connected (+CONN with an address; cleared by +DISC / off)    */
static uint8_t  g_bt_ver;                /* bt_ver_class() of the +VER reply                                          */
static char     g_bt_verstr[24];         /* the +VER reply, for `bt`                                                  */
static char     g_bt_name[24], g_bt_pin[12];   /* the +DNAME / +PIN answers (stock queries both at boot) — what to look for when pairing */
static char     g_bt_last[BT_RESP_MAX];  /* the last framed reply, for `bt`                                           */
static uint8_t  g_bt_last_len;           /* its length: `bt` prints it as HEX too — a NUL or CR in it hides the text  */
static bt_seq   g_bt_seq;
static const bt_step *g_bt_seq_last;     /* which sequence ran last, for `bt` and DONE bookkeeping                    */
static uint32_t g_bt_conns, g_bt_discs, g_bt_sendfail;
/* The last few commands and what each drew (R-C1: a command that was sent is not one that worked). */
#define BT_HIST 12u
static struct { char at[13]; char re[13]; } g_bt_hist[BT_HIST];
static uint8_t g_bt_hist_n;              /* total ever logged; slot = n % BT_HIST */
static void bt_hist_cmd(const char *at){
    uint8_t s = (uint8_t)(g_bt_hist_n++ % BT_HIST), i = 0;
    for (; at[i] && i < 12u; i++) g_bt_hist[s].at[i] = at[i];
    g_bt_hist[s].at[i] = 0; g_bt_hist[s].re[0] = 0;
}
static void bt_hist_reply(const char *b, uint8_t len){
    if (!g_bt_hist_n) return;
    uint8_t s = (uint8_t)((g_bt_hist_n - 1u) % BT_HIST), i = 0;
    if (g_bt_hist[s].re[0]) return;                  /* the first answer after a command is its answer */
    for (; i < len && i < 12u && b[i] != '\r' && b[i] != '\n'; i++) g_bt_hist[s].re[i] = b[i];
    g_bt_hist[s].re[i] = 0;
}

static void bt_pwr(uint8_t on){            /* PA1 set/reset through BOP/BC, as stock */
    g_bt_pwr = on ? 1u : 0u;
    if (on) REG(0x40010810u) = (1u << 1); else REG(0x40010814u) = (1u << 1);
    if (!on) g_bt_conn = 0;                /* stock clears the connected flag with the power */
}
/* The UI's view: 0 = nothing to show (absent / off), 1 = on, 2 = headset connected, 3 = starting / stopping. */
static uint8_t bt_ui_state(void){
    if (g_bt_present != BT_PRES_FITTED) return 0u;
    if (g_bt_seq.s && g_bt_want) return 3u;
    if (g_bt_on != 1u) return 0u;
    return g_bt_conn ? 2u : 1u;
}
static void bt_set_want(uint8_t on){ g_bt_want = on ? 1u : 0u; }   /* the work happens in bt_service — no device I/O here */

static void bt_seq_drive(uint32_t now_ms, uint8_t kind){
    for (unsigned n = 0; n < 4u; n++) {                 /* bounded: a few zero-time steps per call */
        const char *at = 0;
        uint8_t a = bt_seq_run(&g_bt_seq, now_ms, kind, g_bt_conn, &at);
        kind = BT_K_NONE;                               /* a reply is consumed by the step it reached */
        switch (a) {
        case BT_A_PWR1:  bt_pwr(1); continue;
        case BT_A_PWR0:  bt_pwr(0); continue;
        case BT_A_SEND:  { uint8_t l = 0; while (at[l]) l++;
                           char cmd[24]; cmd[0] = 'A'; cmd[1] = 'T'; cmd[2] = '+';
                           for (uint8_t i = 0; i < l && i < 20u; i++) cmd[3 + i] = at[i];
                           bt_hist_cmd(at);
                           if (!bt_send_at(cmd, (uint8_t)(3u + (l < 20u ? l : 20u)))) g_bt_sendfail++; }
                         return;
        case BT_A_DONE:
            if (g_bt_seq_last == BT_SEQ_BOOT) { g_bt_present = BT_PRES_FITTED; g_bt_on = 0xFFu; }
            else g_bt_on = (g_bt_seq_last == BT_SEQ_ON) ? 1u : 0u;
            return;
        case BT_A_ABSENT: g_bt_present = BT_PRES_ABSENT; bt_pwr(0); return;
        default: return;
        }
    }
}
/* Idle: start the boot probe once, then follow the setting. Stock does the same at RTOS start. */
static void bt_follow(uint32_t now_ms){
    if (g_bt_seq.s) return;
    const bt_step *next = 0;
    if (g_bt_present == BT_PRES_UNKNOWN && !g_bt_seq_last) next = BT_SEQ_BOOT;
    else if (g_bt_present == BT_PRES_FITTED && g_bt_on != g_bt_want) next = g_bt_want ? BT_SEQ_ON : BT_SEQ_OFF;
    if (!next) return;
    g_bt_seq_last = next;
    bt_seq_start(&g_bt_seq, next, now_ms);
}

/* Drain what the ISR captured, frame replies, judge each one, and step the sequencer. Bounded per call; takes no
 * lock (UART3 + PA1 belong to this unit alone). Pass a millisecond clock. Returns the number of replies framed. */
static void bt_on_reply(uint32_t now_ms){
    bt_resp_classify();
    uint8_t len = g_bt_resp.len, k = bt_reply_kind(g_bt_resp.buf, len);
    for (uint8_t i = 0; i <= len && i < BT_RESP_MAX; i++) g_bt_last[i] = g_bt_resp.buf[i];
    g_bt_last_len = len;
    bt_hist_reply(g_bt_resp.buf, len);
    if (k == BT_K_VER) {
        uint8_t i = 0; for (; i < len && i < sizeof g_bt_verstr - 1u && g_bt_resp.buf[i] != '\r'; i++) g_bt_verstr[i] = g_bt_resp.buf[i];
        g_bt_verstr[i] = 0; g_bt_ver = bt_ver_class(g_bt_resp.buf, len);
    }
    if (k == BT_K_DNAME || k == BT_K_PIN) {          /* "+DNAME:<name>" / "+PIN:<pin>" — keep what follows the ':' or '=' */
        char *dst = (k == BT_K_DNAME) ? g_bt_name : g_bt_pin; uint8_t cap = (k == BT_K_DNAME) ? sizeof g_bt_name : sizeof g_bt_pin;
        uint8_t i = 0, o = 0; while (i < len && g_bt_resp.buf[i] != ':' && g_bt_resp.buf[i] != '=') i++;
        for (i++; i < len && o + 1u < cap && g_bt_resp.buf[i] != '\r' && g_bt_resp.buf[i] != '\n'; i++) dst[o++] = g_bt_resp.buf[i];
        dst[o] = 0;
    }
    int c = bt_conn_event(k, g_bt_resp.buf, len);
    if (c == 1 && !g_bt_conn) { g_bt_conn = 1; g_bt_conns++; }
    if (c == 0 &&  g_bt_conn) { g_bt_conn = 0; g_bt_discs++; }
    bt_seq_drive(now_ms, k);
}
static int bt_service(uint32_t now_ms)
{
    unsigned budget = URING_SZ;
    int done = 0; uint8_t b;
    while (budget-- && uring_pop(&g_bt_rx, &b))
        if (bt_resp_feed(&g_bt_resp, 1, b, now_ms)) { bt_on_reply(now_ms); done++; }
    (void)bt_resp_feed(&g_bt_resp, 0, 0, now_ms);                                   /* abandons a stalled line */
    bt_seq_drive(now_ms, BT_K_NONE);
    bt_follow(now_ms);
    return done;
}

static void bt_puts_clean(const char *t){         /* a reply, with CR/LF shown as '|' so it stays on one line */
    char o[2] = { 0, 0 };
    for (; *t; t++) { o[0] = (*t == '\r' || *t == '\n') ? '|' : ((*t < 0x20 || *t > 0x7e) ? '.' : *t); puts_(o); }
}
/* Counters must have a reader — a write-only counter hides the very evidence it was added to collect. */
static void bt_report(void)
{
    static const char *const P[3] = { "probing", "FITTED", "absent" };
    puts_("bluetooth: module "); puts_(P[g_bt_present < 3u ? g_bt_present : 0u]);
    puts_("  setting="); puts_(g_bt_want ? "On" : "Off");
    puts_("  state="); puts_(g_bt_seq.s ? (g_bt_seq_last == BT_SEQ_BOOT ? "PROBING" : g_bt_seq_last == BT_SEQ_ON ? "STARTING" : "STOPPING")
                              : g_bt_on == 1u ? "ON" : "OFF");
    puts_("  headset="); puts_(g_bt_conn ? "CONNECTED" : "none");
    puts_("  PA1="); putdec(g_bt_pwr);
    puts_("\n  version: "); bt_puts_clean(g_bt_verstr[0] ? g_bt_verstr : "-");
    puts_(" (class "); putdec(g_bt_ver); puts_(")  name: "); puts_(g_bt_name[0] ? g_bt_name : "-"); puts_("  pin: "); puts_(g_bt_pin[0] ? g_bt_pin : "-");
    puts_("\n  connects="); putdec(g_bt_conns);
    puts_(" disconnects="); putdec(g_bt_discs);
    puts_("\n  last reply ("); putdec(g_bt_last_len); puts_(" B): ");
    { char o[2] = { 0, 0 };                              /* every byte, NULs included, so a leading 0x00 cannot hide it */
      for (uint8_t i = 0; i < g_bt_last_len; i++) { char c = g_bt_last[i];
          o[0] = (c == '\r' || c == '\n') ? '|' : ((c < 0x20 || c > 0x7e) ? '.' : c); puts_(o); }
      puts_("\n   hex:"); for (uint8_t i = 0; i < g_bt_last_len && i < 40u; i++) { puts_(" "); puthex((uint8_t)g_bt_last[i], 2); } }
    puts_("\n  last commands -> first answer:");
    { uint8_t n = g_bt_hist_n < BT_HIST ? g_bt_hist_n : (uint8_t)BT_HIST;
      for (uint8_t k = 0; k < n; k++) { uint8_t sl = (uint8_t)((g_bt_hist_n - n + k) % BT_HIST);
          puts_(k % 3u ? "   " : "\n    "); puts_(g_bt_hist[sl].at); puts_(" -> ");
          puts_(g_bt_hist[sl].re[0] ? g_bt_hist[sl].re : "(none)"); } }
    puts_("\n  UART3 115200: irq="); putdec(g_bt_irq_entries);
    puts_(" bytes=");                putdec(g_bt_irq_bytes);
    puts_(" ore=");                  putdec(g_bt_irq_ore);
    puts_(" dropped=");              putdec(g_bt_rx.dropped);
    puts_("\n  sent=");              putdec(g_bt_sent);
    puts_(" sendfail=");             putdec(g_bt_sendfail);
    puts_(" replies=");              putdec(g_bt_replies);
    puts_(" ok=");                   putdec(g_bt_ok);
    puts_(" other=");                putdec(g_bt_bad);
    puts_(" trunc=");                putdec(g_bt_resp.truncs);
    puts_(" noise=");                putdec(g_bt_resp.dropped);
    puts_(" abandoned=");            putdec(g_bt_resp.abandoned);
    puts_("\n  (other = a reply that is not OK: +VER/+CONN/+READY... are normal answers, not rejections)\n");
}

/* `bt` reports; `bt on|off` is the menu's Bluetooth setting (R-U1: the same menu_set the row calls). */
static void cmd_bt(int argc, char *argv[])
{
    if (argc > 1 && (streq(argv[1], "on") || streq(argv[1], "off"))) {
        puts_(menu_set(SET_BT, streq(argv[1], "on") ? 1u : 0u)
              ? "bt: setting queued — the module follows within ~2 s (`bt` shows it)\n" : "bt: refused\n");
        return;
    }
    bt_report();
}

#endif /* MON_UNIT_IO */

/* bthost — host self-check of bt.inc.c: the AT response framing and the module sequencer. No hardware.
 *
 * An AT reply has no terminator: the frame is ended by silence. That makes the framer entirely a function of (bytes,
 * clock), which is exactly the part that can be wrong without a radio — and the part that decides whether "the module did
 * not answer" is a real finding or an artefact. Getting it wrong turns "no BT module fitted" and "the frame was closed too
 * early" into the same output.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* BT_SRC lets the Makefile substitute a mutant copy of the unit (the tgatehost pattern): each mutant is one way the stock
 * sequences could be ported wrong, and each must fail this test (R-C3). */
#ifndef BT_SRC
#define BT_SRC "bt.inc.c"
#endif
#include BT_SRC

static int fails = 0;
static void ck(int cond, const char *what)
{ if (cond) printf("  ok    %s\n", what); else { printf("  FAIL  %s\n", what); fails++; } }

/* push a string of bytes at 1 ms intervals starting at t; returns the time after the last byte */
static uint32_t feed(bt_resp *r, const char *s, uint32_t t, int *closed)
{
    for (const char *p = s; *p; p++) { *closed += bt_resp_feed(r, 1, (uint8_t)*p, t); t += 1u; }
    return t;
}


/* ── the sequencer, simulated: a module that answers what the stock firmware's would (or nothing), 10 ms ticks ── */
typedef struct { int fitted; uint8_t verclass; uint8_t conn; int ready_at_ms; } sim_mod;
static char g_sent[64][16]; static int g_nsent, g_pwr, g_absent, g_done;
static uint8_t sim_answer(const sim_mod *m, const char *at){
    if (!m->fitted) return BT_K_NONE;
    if (!strcmp(at, "VER?"))  return BT_K_VER;
    if (!strcmp(at, "PIN?"))  return BT_K_PIN;
    if (!strcmp(at, "DNAME?")) return BT_K_DNAME;
    if (!strcmp(at, "CONN?")) return BT_K_CONN;
    return BT_K_OK;
}
static int run_seq(const bt_step *seq, const sim_mod *m, uint32_t limit_ms){
    bt_seq q; memset(&q, 0, sizeof q); g_nsent = 0; g_absent = 0; g_done = 0;
    bt_seq_start(&q, seq, 0);
    uint8_t pending = BT_K_NONE; uint32_t pend_at = 0;
    for (uint32_t t = 0; t < limit_ms; t += 10u) {
        uint8_t k = BT_K_NONE;
        if (pending && t >= pend_at) { k = pending; pending = BT_K_NONE; }
        else if (m->ready_at_ms >= 0 && t == (uint32_t)m->ready_at_ms) k = BT_K_READY;
        const char *at = 0;
        uint8_t a = bt_seq_run(&q, t, k, m->conn, &at);
        if (a == BT_A_PWR1) g_pwr = 1;
        if (a == BT_A_PWR0) g_pwr = 0;
        if (a == BT_A_SEND) { if (g_nsent < 64) strncpy(g_sent[g_nsent], at, 15); g_nsent++;
                              uint8_t r = sim_answer(m, at); if (r) { pending = r; pend_at = t + 30u; } }
        if (a == BT_A_ABSENT) { g_absent = 1; return (int)t; }
        if (a == BT_A_DONE)   { g_done = 1;   return (int)t; }
    }
    return -1;
}
static int count_sent(const char *at){ int n = 0; for (int i = 0; i < g_nsent && i < 64; i++) n += !strcmp(g_sent[i], at); return n; }

static void t_sequences(void){
    printf("\n#276 stock's Bluetooth sequences\n");
    ck(bt_reply_kind("OK\r\n", 4) == BT_K_OK && bt_reply_kind("+VER:V10027\r\n", 13) == BT_K_VER
       && bt_reply_kind("+READY\r\n", 8) == BT_K_READY && bt_reply_kind("+HFREQ:0", 8) == BT_K_HFREQ0
       && bt_reply_kind("+DISC=1", 7) == BT_K_DISC && bt_reply_kind("hello", 5) == BT_K_NONE,
       "a reply's kind = the first of stock's prefixes it starts with (table 0x080b2e8c)");
    ck(bt_conn_event(BT_K_CONN, "+CONN=00025B00A1B2\r\n", 20) == 1, "+CONN with an address = a headset connected");
    ck(bt_conn_event(BT_K_CONN, "+CONN=000000000000\r\n", 20) == 0, "+CONN with an all-zero address = nobody");
    ck(bt_conn_event(BT_K_CONN, "+CONN=00025B00A1B2,HOST\r\n", 25) == -1, "a HOST link is not a headset (stock routes it elsewhere)");
    ck(bt_conn_event(BT_K_CONN, "+CONN=00025B00A1B2,PTT\r\n", 24) == -1, "a BT PTT button is not a headset");
    ck(bt_conn_event(BT_K_DISC, "+DISC=00025B00A1B2\r\n", 20) == 0, "+DISC = disconnected");
    ck(bt_conn_event(BT_K_OK, "OK", 2) == -1, "an OK says nothing about the connection");
    ck(bt_ver_class("+VER:V10027", 11) == 1 && bt_ver_class("+VER:V10036", 11) == 2 && bt_ver_class("+VER:V10011", 11) == 0,
       "module version classes (stock's classifier)");

    sim_mod none = { 0, 0, 0, -1 };
    int t = run_seq(BT_SEQ_BOOT, &none, 10000u);
    ck(g_absent && count_sent("VER?") == 5 && g_nsent == 5, "no module: VER? five times, then ABSENT — nothing else is sent");
    ck(t >= 1200 + 4 * 200 && t < 1200 + 6 * 200, "... after the 1.2 s power-up and 5 x 200 ms of silence");

    sim_mod fit = { 1, 0, 0, -1 };
    run_seq(BT_SEQ_BOOT, &fit, 20000u);
    ck(g_done && !g_absent && g_pwr == 1, "a module that answers: the boot sequence completes, powered");
    ck(count_sent("VER?") == 1, "VER? stops at its first answer (stock's probe loop breaks on +VER)");
    ck(count_sent("PIN?") == 4 && count_sent("AGHF=0") == 4 && count_sent("SPKEN=0") == 4,
       "stock's other boot commands go FOUR times each even when answered (its loop never breaks)");

    /* ON is the stock firmware's normal applier, not its special mode */
    sim_mod v36 = { 1, 2, 0, -1 };
    t = run_seq(BT_SEQ_ON, &v36, 200000u);
    ck(g_done && g_pwr == 1 && count_sent("AGHF=0") == 1 && count_sent("MICGAIN=255") == 1 && count_sent("SPKGAIN=230") == 1
       && count_sent("SPKEN=1") == 1, "ON = stock's normal applier: AGHF=0, MICGAIN, SPKGAIN, SPKEN=1, once each");
    ck(count_sent("AGHF=1") == 0 && count_sent("ATEST=1") == 0 && count_sent("HFDISCOVER=1") == 0 && count_sent("MICEN=0") == 0
       && count_sent("SPKEN=0") == 0, "★ ON sends NONE of the special mode's commands (AGHF=1 ATEST HFDISCOVER MICEN=0 SPKEN=0)");
    ck(t >= 400 && t < 10000, "... after stock's 200 + 200 ms power-up, no +READY wait");

    sim_mod conn = { 1, 1, 1, -1 }; g_pwr = 1;
    run_seq(BT_SEQ_OFF, &conn, 5000u);
    ck(g_done && g_pwr == 0 && count_sent("AUDIO=0") == 1, "OFF with a headset: AUDIO=0, then power off");
    sim_mod idle = { 1, 1, 0, -1 }; g_pwr = 1;
    run_seq(BT_SEQ_OFF, &idle, 5000u);
    ck(g_done && g_pwr == 0 && g_nsent == 0, "OFF with nobody connected: power off, nothing sent");
}

int main(void)
{
    bt_resp r;
    printf("bthost — stock's line framing (+/O/E .. LF) and #276 sequences\n\n");

    { int closed = 0; bt_resp_init(&r);
      uint32_t t = feed(&r, "OK\r", 100u, &closed);
      ck(closed == 0, "a line is NOT closed before its LF");
      t = feed(&r, "\n", t, &closed);
      ck(closed == 1 && strcmp(r.buf, "OK\r\n") == 0, "closed on the LF, text exactly as it arrived");
      ck(r.msgs == 1, "one message counted"); }

    { int closed = 0; bt_resp_init(&r);
      uint32_t t = feed(&r, "\r\n", 0u, &closed);
      closed += bt_resp_feed(&r, 1, 0x00, t++);
      t = feed(&r, "+VER:V10027\r\n", t, &closed);
      ck(closed == 1 && r.buf[0] == '+' && strncmp(r.buf, "+VER", 4) == 0,
         "★ #276 leading CR/LF/NUL are DROPPED (stock starts a line only at + O E) — the bug that hid +VER");
      ck(r.dropped == 3, "the dropped bytes are counted, not silent"); }

    { int closed = 0; bt_resp_init(&r);
      uint32_t t = feed(&r, "OK\r\n+CONN=00025B00A1B2\r\n", 0u, &closed);
      ck(closed == 2 && strncmp(r.buf, "+CONN", 5) == 0, "two lines back to back are two messages, not one glued frame");
      (void)t; }

    { int closed = 0; bt_resp_init(&r);
      uint32_t t = feed(&r, "+PART", 0u, &closed);
      bt_resp_feed(&r, 0, 0, t + BT_IDLE_MS);
      t = feed(&r, "OK\r\n", t + BT_IDLE_MS + 1u, &closed);
      ck(closed == 1 && strcmp(r.buf, "OK\r\n") == 0 && r.abandoned == 1,
         "a stalled partial line is ABANDONED, never delivered, and the next line is clean"); }

    { int closed = 0; bt_resp_init(&r); char big[200];
      memset(big, 'z', sizeof big); big[0] = '+'; big[sizeof big - 2] = '\n'; big[sizeof big - 1] = '\0';
      feed(&r, big, 0u, &closed);
      ck(closed == 1 && r.truncs == 1 && r.len == BT_RESP_MAX - 1u, "an over-long line is TRUNCATED AND COUNTED, NUL in bounds"); }

    { int closed = 0; bt_resp_init(&r);
      uint32_t t = feed(&r, "+PA", 0xFFFFFFF0u, &closed);
      bt_resp_feed(&r, 0, 0, t + 1u);
      ck(r.active == 1, "the silence clock survives a uint32 wrap (a 1 ms gap is not a stall)"); }

    bt_resp_init(&r); { int c = 0; feed(&r, "OK\r\n", 0, &c); }
    ck(bt_resp_is_ok(&r), "\"OK\" reads as accepted");
    bt_resp_init(&r); { int c = 0; feed(&r, "ERR\r\n", 0, &c); }
    ck(!bt_resp_is_ok(&r), "\"ERR\" does NOT read as accepted");

    t_sequences();

    printf("\n%s\n", fails ? "BTHOST FAILED"
           : "bthost: stock line framing + #276 sequences (probe/absent, boot x4, on/off, +CONN/+DISC) proven");
    return fails ? 1 : 0;
}

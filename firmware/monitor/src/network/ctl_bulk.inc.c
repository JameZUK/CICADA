/* ctl_bulk.inc.c — the bulk transport's console: `ctl bulk`, its loss measurement (#129) ========================
 *
 * The transport itself (a blob aired as segments after a message, and the receive router that parks them) lives in
 * ctl_burst.inc.c / ctl_burst_tx.inc.c; the receive park and the transmit blob live in the pairing arena (rf.inc.c).
 * This unit only drives and reports them from the console, so the transport's host tests carry no console code.
 * After ctl_burst_tx.inc.c (ctlb_tx_over) and rf.inc.c (the arena); before ctl_msg.inc.c's `ctl` dispatch uses it
 * through its forward declaration. */
/* ── `ctl bulk`: the bulk transport's own measurement (#129 S2a) ──────────────────────────────────────────────────
 * The hybrid pairing airs ~160 blocks per over where a control message airs at most 8, so how many blocks a long train
 * loses, at the pairing power ladder and at Very Low, decides how many airings a pairing needs. This sends a test blob
 * of a known pattern as a bulk-only over (preambles, the segments, the terminator — no control message), and the
 * receiver parks it through the same router the pairing will use and checks every parked block against the pattern.
 *   ctl bulk rx [len]    arm the receive park in the arena for a `len`-byte blob (DECIMAL, default 1584)
 *   ctl bulk tx [len] [vlow|low|mid|high|turbo|p5|p6|p7|p8]   KEYS THE PA: one over (p<n> = n/8 of Very Low, the
 *                        pairing ladder's window 0; default vlow)
 *   ctl bulk [show]      armed= 0 none, 1 this test's park, 2 a pairing's (its blob is not checked here); the router's
 *                        counters (crcbad = blocks whose CRC checked nowhere, tail = the SCT's CRC-32
 *                        blocks, moved/lone = placed with their header named wrong / lost), and on an armed receiver the
 *                        blob's state: units parked of wanted (data + the 32 parity units, #160), per segment, how
 *                        many parked units differ from what was aired (bad — data against the pattern, parity against
 *                        the pattern's parity: a CRC-16 that passed a wrong block; it must stay 0), complete= (any of
 *                        the data units' count parked, none bad: what a pairing would rebuild) and data= (the data
 *                        units parked as aired)
 *   ctl bulk off         disarm and free the arena (wiped); a pairing's park is left alone */
#define CTLB_BULK_TEST_LEN  1584u      /* an ML-KEM-1024 ek or ct (1,568 B) + its 16-byte trailer */
#define CTLB_BULK_TEST_SESS 0xB5u      /* the measurement's session byte (a pairing uses its own) */
#define CTLB_BULK_TX_OFF    2304u      /* the transmit blob's place in the arena, after the receive park */
_Static_assert(sizeof(ctlb_bulk_park) <= CTLB_BULK_TX_OFF, "the receive park ends before the transmit blob");
#define CTLB_BULK_ARENA     (CTLB_BULK_TX_OFF + CTLB_BULK_MAX + CTLB_BULK_PARB)   /* park, transmit blob, its parity */
_Static_assert(CTLB_BULK_ARENA <= RFTAPE_SZ, "the arena holds the park, a transmit blob and its parity units");
/* Disarm the receive park so its memory may be wiped or re-used: a route the RX thread is in the middle of (it loaded
 * `park` before the disarm and has not written yet — the threads are round-robin) is waited out (ctl_burst.inc.c
 * ctlb_bulk_route). Console thread only. */
static void ctlb_bulk_disarm(void)
{
    /* what the park still lacked, kept for `ctl bulk` after the park is gone (#139: which unit a stalled pairing never
     * got). Read before the disarm: a route still parking meanwhile can only shrink the list, never corrupt it. */
    if (g_bulk_rx.park)
        g_bulk_rx.miss_n = (uint16_t)ctlb_bulk_missing(g_bulk_rx.park, g_bulk_rx.miss, sizeof g_bulk_rx.miss);
    g_bulk_rx.park = 0;
    while (g_bulk_rx.inflight) k_yield();
}
/* The measurement's blob: byte i of pattern `seed`. Seed 0 is the pattern every earlier measurement used; another seed
 * moves every unit's bytes and keeps its position, so a unit lost every airing is told apart: a hole that stays at its
 * index is a position on the air, one that moves with the seed is the bytes the receiver cannot take (#139). */
static uint8_t g_bulk_seed;                          /* the seed the armed receive checks its units against */
static uint8_t ctlb_bulk_pattern(unsigned i, unsigned seed)
{ uint32_t x = ((uint32_t)i + (uint32_t)seed * 0x10000u) * 2654435761u; return (uint8_t)((x >> 24) ^ (x >> 11) ^ 0x5Au); }
static void ctlb_bulk_list(const uint8_t *m, unsigned n, unsigned shown)
{
    unsigned i;
    putdec((int)n); puts_(n == 1u ? " unit" : " units");
    if (!n) return;
    puts_(" ["); for (i = 0; i < n && i < shown; i++) { if (i) putc_(','); putdec((int)m[i]); }
    if (n > shown) puts_(",...");
    putc_(']');
}

static void ctlb_bulk_show(void)
{
    const ctlb_bulk_rx *b = &g_bulk_rx;
    const ctlb_bulk_park *p = g_arena_owner == ARENA_BULK ? b->park : 0;   /* a pairing's park is not the test pattern */
    puts_("bulk rx: armed="); putdec(b->park ? (g_arena_owner == ARENA_BULK ? 1 : 2) : 0);
    puts_(" hdr="); putdec(b->hdr); puts_(" hdrflag="); putdec(b->hdr_flag); puts_(" hdrbad="); putdec(b->hdr_bad);
    puts_(" parked="); putdec(b->blk); puts_(" dup="); putdec(b->dup); puts_(" crcbad="); putdec(b->crcbad);
    puts_(" tail="); putdec(b->tail); puts_(" moved="); putdec(b->moved); puts_(" lone="); putdec(b->lone);
    puts_(" conflict="); putdec(b->conflict); puts_(" flag="); putdec(b->flag);
    puts_(" span_ms="); putdec(b->tk_first ? (int)(b->tk_last - b->tk_first) : 0);
    /* which units: the armed park's (a pairing's too), and the last disarmed one's (#139) */
    if (b->park) { uint8_t m[sizeof b->miss]; unsigned n = ctlb_bulk_missing(b->park, m, sizeof m);
                   puts_("\n  armed park lacks "); ctlb_bulk_list(m, n, sizeof m); }
    puts_("\n  last disarmed park lacked "); ctlb_bulk_list(b->miss, b->miss_n, sizeof b->miss);
    if (p) {
        unsigned s, u, j, bad = 0u, want = CTLB_BULK_TUNITS(p->len), nd = CTLB_BULK_NUNITS(p->len), got = 0u, dgot = 0u;
        puts_("\n  blob len="); putdec(p->len); puts_(" seed="); putdec((int)g_bulk_seed);
        for (s = 0; s < CTLB_BULK_NSEG(p->len); s++) {
            unsigned n = ctlb_bulk_seg_units(p->len, s), sg = 0u;
            for (u = s * CTLB_BULK_UNITS_SEG; u < s * CTLB_BULK_UNITS_SEG + n; u++) {
                if (!ctlb_bulk_seen(p, u)) continue;
                sg++;
                if (u >= nd) continue;                             /* a parity unit: judged below (ctlb_bulk_par_bad) */
                dgot++;
                for (j = 0; j < CTLB_BULK_UNIT; j++) {             /* a parked unit that is not the pattern: a CRC miss */
                    unsigned at = u * CTLB_BULK_UNIT + j;
                    if (p->unit[u][j] != (at < p->len ? ctlb_bulk_pattern(at, g_bulk_seed) : 0u)) { bad++; break; }
                }
            }
            got += sg;
            puts_(" seg"); putdec((int)s); putc_('='); putdec((int)sg); putc_('/'); putdec((int)n);
        }
        { uint32_t pb = ctlb_bulk_par_bad(p, ctlb_bulk_pattern, g_bulk_seed);    /* #160: the parity units too */
          for (u = 0; u < CTLB_BULK_PAR; u++) bad += (pb >> u) & 1u; }
        if (got != ctlb_bulk_have(p)) puts_("\n  (the park changed while it was read)");   /* the RX thread parks meanwhile */
        /* complete = what a pairing would take: any nd of the units (#160), none of the data wrong; data= is the
         * blob as aired, before any rebuild */
        puts_("\n  units="); putdec((int)got); putc_('/'); putdec((int)want);
        puts_(" missing="); putdec((int)(want - got)); puts_(" bad="); putdec((int)bad);
        puts_(" complete="); putdec(got >= nd && !bad);
        puts_(" data="); putdec((int)dgot); putc_('/'); putdec((int)nd);
    }
    putc_('\n');
}

static void ctlb_bulk_cmd(int argc, char *argv[])
{
    const char *v = argc > 2 ? argv[2] : "show";
    if (streq(v, "off")) {
        if (g_arena_owner != ARENA_BULK) { puts_("bulk: nothing of `ctl bulk` is armed (a pairing's park is the pairing's)\n"); return; }
        ctlb_bulk_disarm();
        arena_release(ARENA_BULK);
        puts_("bulk: off (arena wiped and freed)\n"); return;
    }
    if (streq(v, "rx")) {
        unsigned len = argc > 3 ? parse_dec(argv[3], 0) : CTLB_BULK_TEST_LEN;
        uint8_t *a;
        ctlb_bulk_park *p;
        unsigned seed = argc > 4 ? parse_dec(argv[4], 256u) : 0u;
        if (len == 0u || len > CTLB_BULK_MAX || seed > 255u) { puts_("usage: ctl bulk rx [len DECIMAL 1..1600] [seed DECIMAL 0..255]\n"); return; }
        a = (uint8_t *)arena_claim(ARENA_BULK, CTLB_BULK_ARENA);
        if (!a) { puts_("bulk rx: refused — the arena is in use (a pairing, or `rf tape` recording or streaming)\n"); return; }
        ctlb_bulk_disarm();
        aesfh_wipe(a, sizeof(ctlb_bulk_park));
        p = (ctlb_bulk_park *)(void *)a;
        p->len = (uint16_t)len; p->sess = CTLB_BULK_TEST_SESS; g_bulk_seed = (uint8_t)seed;
        g_bulk_rx.hdr = g_bulk_rx.hdr_flag = g_bulk_rx.hdr_bad = g_bulk_rx.blk = g_bulk_rx.flag = g_bulk_rx.dup = 0u;
        g_bulk_rx.conflict = g_bulk_rx.crcbad = g_bulk_rx.tail = g_bulk_rx.moved = g_bulk_rx.lone = 0u;
        g_bulk_rx.tk_first = g_bulk_rx.tk_last = 0u;
        g_bulk_rx.park = p;                                     /* last: the RX thread parks from here on */
        puts_("bulk rx: ARMED for "); putdec((int)len); puts_(" B ("); putdec((int)CTLB_BULK_NUNITS(len));
        puts_(" + "); putdec((int)CTLB_BULK_PAR); puts_(" parity units in "); putdec((int)CTLB_BULK_NSEG(len)); puts_(" segments, seed "); putdec((int)seed); puts_(")\n"); return;
    }
    if (streq(v, "tx")) {
        unsigned len = argc > 3 ? parse_dec(argv[3], 0) : CTLB_BULK_TEST_LEN, i;
        uint8_t pl1 = (uint8_t)(PWR_VLOW + 1u), *a;
        ctlb_bulk_tail bt;
        uint32_t t0, naks0 = g_ctlb_tx_naks;
        int ok;
        unsigned seed = argc > 5 ? parse_dec(argv[5], 256u) : 0u;
        if (len == 0u || len > CTLB_BULK_MAX || seed > 255u) {
            puts_("usage: ctl bulk tx [len DECIMAL 1..1600] [level|p5..p8] [seed DECIMAL 0..255]\n"); return; }
        if (argc > 4) {
            const char *w = argv[4];
            if (w[0] == 'p' && w[1] >= '5' && w[1] <= '8' && !w[2]) pl1 = PL1_PAIR((uint8_t)(w[1] - '0'));
            else { uint8_t l = pwr_parse(w);
                   if (l == 0xFFu) { puts_("ctl bulk tx: level is vlow|low|mid|high|turbo or p5..p8 — nothing keyed\n"); return; }
                   pl1 = (uint8_t)(l + 1u); }
        }
        a = (uint8_t *)arena_claim(ARENA_BULK, CTLB_BULK_ARENA);
        if (!a) { puts_("bulk tx: refused — the arena is in use (a pairing, or `rf tape` recording or streaming)\n"); return; }
        for (i = 0; i < CTLB_BULK_NUNITS(len) * CTLB_BULK_UNIT; i++)      /* zero past len: the bytes a unit airs */
            a[CTLB_BULK_TX_OFF + i] = i < len ? ctlb_bulk_pattern(i, seed) : 0u;
        bt.data = a + CTLB_BULK_TX_OFF; bt.len = len; bt.sess = CTLB_BULK_TEST_SESS;
        bt.par = ctlb_bulk_par_make(bt.data, len, a + CTLB_BULK_TX_OFF + CTLB_BULK_MAX) == 0
                 ? a + CTLB_BULK_TX_OFF + CTLB_BULK_MAX : 0;               /* (0: refused at TX, ok=0 below) */
        puts_("bulk tx: "); putdec((int)len); puts_(" B, "); putdec((int)ctlb_bulk_bursts(&bt));
        puts_(" bursts after the preambles — KEYING\n");
        t0 = k_ticks;
        ok = ctlb_tx_over(0, 0u, g_dmr_tg, g_dmr_id, 1, 0, 0u, ctlb_next_ns(), pl1, &bt, 0u);
        t0 = k_ticks - t0;
        if (g_bulk_rx.park) aesfh_wipe(a + CTLB_BULK_TX_OFF, CTLB_BULK_MAX + CTLB_BULK_PARB);   /* a receive is armed here too */
        else                arena_release(ARENA_BULK);
        puts_("bulk tx: ok="); putdec(ok); puts_(" over_ms="); putdec((int)t0);
        puts_(" key_ms="); putdec(g_ctlb_t_key_ms); puts_(" unkey_ms="); putdec(g_ctlb_t_unkey_ms);
        puts_(" rearm_ms="); putdec(g_ctlb_t_rearm_ms); puts_(" naks=+"); putdec((int)(g_ctlb_tx_naks - naks0));
        puts_(" pl1=0x"); puthex(pl1, 2); puts_(" khz="); putdec((int)g_cur_khz); putc_('\n');
        return;
    }
    ctlb_bulk_show();
}

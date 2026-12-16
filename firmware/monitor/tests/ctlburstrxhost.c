/* ctlburstrxhost — host self-check of the control-burst receive side (ctl_burst_rx.inc.c).
 *
 * The property this file exists for: a control message that vanishes must be attributable. sct_wait_drain eats every
 * inbound frame it reads (that is its job, and CHAN_D deliveries can be lost that way), so the park must never drop
 * silently — a full ring counts g_cbstash_drop, an oversized frame counts g_cbstash_trunc, and a burst that is not ours
 * counts g_ctlb_rx_notours. Every test below asserts a counter, not just an outcome. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t mon_irq_save(void){ return 0u; }              /* stub: IRQ guard (mon.h) — the receive log and the preamble record are taken under it */
static void mon_irq_restore(uint32_t s){ (void)s; }
#include "ctl_burst.inc.c"
static uint16_t g_radio_rssi;   /* stub: ctlb_rx_route77 latches the per-message RSSI (mode_dmr.inc.c) */
static void rssi_trace_burst(void) { }   /* stub: the sampling trace lives in mode_dmr.inc.c */
static volatile uint32_t k_ticks;   /* stub: ctlb_service stamps its pump gap on the kernel tick (kernel.inc.c) */
static volatile uint32_t g_disp_tk[4];   /* stub: per-thread dispatch ticks (kernel.inc.c) */
static void con_sec_snap(void) { }   /* stub: console section ticks (kernel.inc.c) */
static uint16_t g_cd_0d_n;                /* the 0x0d end-of-call count (voice.inc.c in firmware) */
static unsigned g_rxbad_n;                 /* stub: `sct tape rxbad`'s trigger (sct.inc.c), counted */
static void tape_note_rxbad(void){ g_rxbad_n++; }
#ifndef CTLBRX_SRC                        /* the Makefile compiles sed mutants through this */
#define CTLBRX_SRC "ctl_burst_rx.inc.c"
#endif
#include CTLBRX_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

static ctlb_rx R;
static void reset(void)
{
    memset(g_cbstash,0,sizeof g_cbstash); memset(g_cbstash_fp,0,sizeof g_cbstash_fp);
    memset(g_cbstash_len,0,sizeof g_cbstash_len);
    g_cbstash_w=g_cbstash_r=g_cbstash_n=0; g_cbstash_drop=g_cbstash_trunc=g_cbstash_push_n=0;
    g_cbstash_on=1; g_ctlb_rx_msgs=g_ctlb_rx_notours=0;
    ctlb_rx_init(&R);
    memset(&g_ctlb_resp_in,0,sizeof g_ctlb_resp_in); memset(&g_ctlb_resp_due,0,sizeof g_ctlb_resp_due);
    memset(&g_ctlb_resp_cand,0,sizeof g_ctlb_resp_cand); g_ctlb_resp_withheld=0;
    g_ctlb_resp_rx=g_ctlb_resp_due_n=0; g_ctlb_resp_due_sap=0;
    memset(&g_ctlb_pre,0,sizeof g_ctlb_pre);   /* #172: no over's preambles carried over */
}
/* build the inbound frame shape the drain hands us: f[0]=0x43 f[1]=FP f[2]=LEN f[3..]=body */
static int mkframe(uint8_t *f, uint8_t fp, const uint8_t *body, uint8_t len)
{ f[0]=0x43; f[1]=fp; f[2]=len; for(uint8_t i=0;i<len;i++) f[3+i]=body[i]; return 3+len; }

/* 1. the park: FIFO, and nothing lost without a counter */
static void t_park(void)
{
    uint8_t f[40], body[CTLB_BLK_LEN], fp, out[CBSTASH_PAY], len;
    reset();
    CK(cbstash_pop(&fp,out,&len) == 0, "empty park pops nothing");

    for (unsigned i=0;i<CTLB_BLK_LEN;i++) body[i]=(uint8_t)(0xA0+i);
    cbstash_push(f, mkframe(f, CTLB_FP_RATE12, body, CTLB_BLK_LEN));
    CK(g_cbstash_n == 1, "parked");
    CK(cbstash_pop(&fp,out,&len) == 1, "popped");
    CK(fp == CTLB_FP_RATE12, "FrameProperty carried, got 0x%02x", fp);
    CK(len == CTLB_BLK_LEN, "body length %u", len);
    CK(memcmp(out, body, CTLB_BLK_LEN) == 0, "body byte-identical");

    /* a full ring must count the drop, never lose silently */
    reset();
    for (unsigned i=0;i<CBSTASH_N+3u;i++) {
        body[0]=(uint8_t)i;
        cbstash_push(f, mkframe(f, CTLB_FP_RATE12, body, CTLB_BLK_LEN));
    }
    CK(g_cbstash_n == CBSTASH_N, "ring holds %u", g_cbstash_n);
    CK(g_cbstash_drop == 3, "★ 3 drops must be COUNTED, got %u", g_cbstash_drop);
    CK(g_cbstash_push_n == CBSTASH_N+3u, "every push counted");

    /* an oversized frame must count the truncation, never overrun */
    reset();
    { uint8_t big[64]; memset(big,0xEE,sizeof big);
      uint8_t bf[80]; bf[0]=0x43; bf[1]=CTLB_FP_RATE12; for(unsigned i=0;i<60;i++) bf[2+i]=big[i];
      cbstash_push(bf, 62);
      CK(g_cbstash_n == 0, "oversized frame not parked");
      CK(g_cbstash_trunc == 1, "★ truncation COUNTED, got %u", g_cbstash_trunc); }

    /* FIFO order across a wrap */
    reset();
    for (unsigned i=0;i<CBSTASH_N;i++){ body[0]=(uint8_t)i; cbstash_push(f, mkframe(f,CTLB_FP_RATE12,body,CTLB_BLK_LEN)); }
    for (unsigned i=0;i<CBSTASH_N;i++){ CK(cbstash_pop(&fp,out,&len)==1,"pop %u",i);
                                        CK(out[0]==(uint8_t)i,"FIFO order at %u: got %u",i,out[0]); }
    for (unsigned i=0;i<CBSTASH_N;i++){ body[0]=(uint8_t)(0x50+i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,body,CTLB_BLK_LEN)); }
    for (unsigned i=0;i<CBSTASH_N;i++){ cbstash_pop(&fp,out,&len);
                                        CK(out[0]==(uint8_t)(0x50+i),"FIFO across the wrap at %u",i); }

    /* the park can be switched off and then behaves as if it never existed */
    reset(); g_cbstash_on = 0;
    cbstash_push(f, mkframe(f, CTLB_FP_RATE12, body, CTLB_BLK_LEN));
    CK(g_cbstash_n == 0 && g_cbstash_push_n == 0, "park off = inert");
}

/* a v2 message (#146): its header, and the blocks of airing `air` into vb; returns the block count */
static unsigned v2m(uint8_t hdr[CTLB_HDR_LEN], uint8_t vb[][CTLB_BLK_LEN], const uint8_t *msg, unsigned len, uint32_t dst,
                    uint32_t src, uint8_t ns, unsigned air)
{ ctlb_v2_hdr_build(hdr, dst, src, (len + 7u) / 8u, ns, 0, 1); return ctlb_v2_blocks(vb, msg, len, src, ns, air); }
#define VB uint8_t vb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN]
/* v1-shaped helpers over v2 (#146): a len-byte message's blocks per airing; its header from that count; block i of the
 * airing its header names (sender and N(S) read back from the header, so a later ctlb_hdr_set_ns is honoured) */
#define V2NB(len) CTLB_V2_BLOCKS(((len) + 7u) / 8u)
static void v2hdr(uint8_t h[CTLB_HDR_LEN], uint32_t dst, uint32_t src, unsigned nb, int grp)
{ ctlb_v2_hdr_build(h, dst, src, nb - CTLB_V2_PAR - 1u, 0u, grp, 1); }
static void v2blk(uint8_t blk[CTLB_BLK_LEN], const uint8_t h[CTLB_HDR_LEN], const uint8_t *msg, unsigned len, unsigned i)
{
    uint8_t vb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN]; uint32_t d, s; unsigned k; uint8_t ns, g, r;
    ctlb_v2_hdr_parse(h, &d, &s, &k, &ns, &g, &r); ctlb_v2_blocks(vb, msg, len, s, ns, 0u);
    memcpy(blk, vb[i], CTLB_BLK_LEN);
}

/* 2. end-to-end: header + blocks through the park and the pump */
static void t_pump(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], msg[45]; VB;
    unsigned i, nb;
    for (i=0;i<45;i++) msg[i]=(uint8_t)(i*5u+2u);
    nb = v2m(hdr, vb, msg, 45, 0x001234u, 0x00ABCDu, 1u, 0u);

    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    CK(ctlb_rx_pump(&R) == 0, "header alone completes nothing");
    CK(R.k == 6u && R.active, "a message armed: k=%u", R.k);

    for (i=0;i<nb;i++) cbstash_push(f, mkframe(f, CTLB_FP_RATE12, vb[i], CTLB_BLK_LEN));
    CK(ctlb_rx_pump(&R) == 1, "★ the message completes");
    CK(memcmp(R.buf, msg, 45) == 0, "★ reassembled byte-identically");
    CK(R.src == 0x00ABCDu && R.dst == 0x001234u, "addresses carried");
    CK(g_ctlb_rx_msgs == 1, "counted");

    /* all bursts parked before a single pump — the normal case, since the pump runs per service tick */
    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb && i<CBSTASH_N-1u;i++) cbstash_push(f, mkframe(f,CTLB_FP_RATE12,vb[i],CTLB_BLK_LEN));
    CK(g_cbstash_drop == 0, "no drops at this depth");
    (void)ctlb_rx_pump(&R);
    CK(R.held == i, "%u rows in after one pump", R.held);
}

/* the message's header arrival survives a late pump: parked at tick 1000, blocks after, a stray Response (the peer's ACK)
 * after those, and the pump only runs at 2500 — the stamp is still 1000, not the pump, not the stray. */
static void t_hdr_tick(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], msg[16], rsp[CTLB_HDR_LEN]; VB;
    unsigned i;
    for (i=0;i<16;i++) msg[i]=(uint8_t)(i*3u+1u);
    (void)v2m(hdr, vb, msg, 16, 0x001234u, 0x00ABCDu, 1u, 0u);
    reset(); g_ctlb_rx_hdr_tk = 0;
    k_ticks = 1000u; cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    /* its k = 2 data rows complete it (the parity rows would follow; the 6-slot stash is a pipeline the service drains) */
    for (i=0;i<2u;i++){ k_ticks += 60u; cbstash_push(f, mkframe(f, CTLB_FP_RATE12, vb[i], CTLB_BLK_LEN)); }
    memset(rsp, 0, sizeof rsp); rsp[0] = CTLB_DPF_RESPONSE;
    k_ticks += 240u; cbstash_push(f, mkframe(f, CTLB_FP_HEADER, rsp, CTLB_HDR_LEN));
    k_ticks = 2500u;
    CK(ctlb_rx_pump(&R) == 1, "the message completes");
    CK(ctl_msg_hdr_tick() == 1000u, "★ #246 its header's ARRIVAL tick is kept, not the pump's or the stray's (%u)", ctl_msg_hdr_tick());
}

/* FrameProperty bit 6 (the SCT's failed-validation mark), as the stock burst decoder treats it for HEADERS: a flagged header
 * is refused — incl. a Response. A flagged BLOCK is judged by its own CRC (v2, #146): the mark is no verdict (#129 S2a). */
static void t_flagged(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], msg[24]; VB;
    unsigned i;
    uint32_t resp0;
    for (i=0;i<24;i++) msg[i]=(uint8_t)(i*3u+1u);
    (void)v2m(hdr, vb, msg, 24, 0x001234u, 0x00ABCDu, 1u, 0u);
    reset(); g_ctlb_rx_hdr_flagged = 0;
    cbstash_push(f, mkframe(f, (uint8_t)(CTLB_FP_HEADER | CTLB_FP_FAILED), hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(!R.active && R.n_hdr == 0, "★ #230 a bit-6 HEADER does not start a message (stock case 6)");
    CK(g_ctlb_rx_hdr_flagged == 1, "★ #230 ...and is counted (hdrflag=%u)", g_ctlb_rx_hdr_flagged);
    resp0 = g_ctlb_resp_rx;
    { uint8_t rh[CTLB_HDR_LEN]; ctlb_resp_build(rh, 0x001234u, 0x00ABCDu, 0, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 0);
      cbstash_push(f, mkframe(f, (uint8_t)(CTLB_FP_HEADER | CTLB_FP_FAILED), rh, CTLB_HDR_LEN)); }
    (void)ctlb_rx_pump(&R);
    CK(g_ctlb_resp_rx == resp0 && g_ctlb_rx_hdr_flagged == 2, "★ #230 a bit-6 RESPONSE is not taken as an ACK");
    /* a clean header, then every block arrives flagged: each is judged by its own CRC, and they are intact */
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<3u;i++) cbstash_push(f, mkframe(f, (uint8_t)(CTLB_FP_RATE12 | CTLB_FP_FAILED), vb[i], CTLB_BLK_LEN));
    CK(ctlb_rx_pump(&R) == 1 && memcmp(R.buf, msg, 24) == 0, "★ #146 bit-6 BLOCKS whose CRC checks are kept: the message completes");
    /* a block whose bytes were hit is refused by its CRC, bit 6 or not */
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    vb[0][5] ^= 0x10u;
    cbstash_push(f, mkframe(f, CTLB_FP_RATE12, vb[0], CTLB_BLK_LEN));
    (void)ctlb_rx_pump(&R);
    CK(R.active && R.held == 0 && R.n_bad >= 1u, "★ #146 a damaged block is refused by its CRC (held %u bad %u)", R.held, R.n_bad);
}

/* 3. bursts that are not ours must be counted and must not disturb reassembly */
static void t_not_ours(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], msg[24], junk[12]; VB;
    unsigned nb;
    memset(msg,0x3C,sizeof msg); memset(junk,0xFF,sizeof junk);
    nb = v2m(hdr, vb, msg, 24, 1, 2, 1u, 0u);

    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);

    /* a VOICE burst arrives mid-message — it shares the ring and must be ignored entirely */
    cbstash_push(f, mkframe(f, 0x11u, junk, 9));            /* voice burst */
    cbstash_push(f, mkframe(f, CTLB_T_VOICE_LC, junk, 9));  /* voice LC header */
    cbstash_push(f, mkframe(f, CTLB_T_CSBK, junk, 10));     /* CSBK */
    cbstash_push(f, mkframe(f, 0x17u, junk, 12));           /* type 7 with the voice bit set */
    CK(ctlb_rx_pump(&R) == 0, "no message completed from foreign bursts");
    CK(g_ctlb_rx_notours == 4, "★ 4 foreign bursts counted, got %u", g_ctlb_rx_notours);
    CK(R.held == 0, "★ reassembly UNDISTURBED by foreign bursts (held=%u)", R.held);
    CK(R.active, "and still armed");

    /* now the real blocks complete it */
    for (unsigned i=0;i<nb;i++) cbstash_push(f, mkframe(f,CTLB_FP_RATE12,vb[i],CTLB_BLK_LEN));
    CK(ctlb_rx_pump(&R) == 1, "completes after the foreign traffic");
    CK(memcmp(R.buf, msg, 24) == 0, "★ payload unaffected by the interleaved voice");
}

/* 3b. A restart: the far end sends a NEW message (another N(S)) while one is part-built. The partial must be dropped and
 * the arrival counter reset, or the new message's blocks land beside stale rows — v1's "complete garbage" (2026-12-07).
 * v2 (#146): a header naming the SAME identity is a retry and keeps its rows (ctlbursthost t_v2_fresh); another one
 * starts afresh. */
static void t_restart(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], hb[CTLB_HDR_LEN], a[36], b[36]; VB;
    uint8_t vbb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
    unsigned i, nb;
    for (i=0;i<36;i++){ a[i]=(uint8_t)(0x10+i); b[i]=(uint8_t)(0x80+i); }
    (void)v2m(hdr, vb, a, 36, 1, 2, 1u, 0u);
    nb = v2m(hb, vbb, b, 36, 1, 2, 2u, 0u);

    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    /* two rows of message A arrive, then the far end starts message B */
    for (i=0;i<2u;i++) cbstash_push(f, mkframe(f,CTLB_FP_RATE12,vb[i],CTLB_BLK_LEN));
    ctlb_rx_pump(&R);
    CK(R.held == 2, "two rows of A in, held %u", R.held);

    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hb, CTLB_HDR_LEN));   /* B */
    ctlb_rx_pump(&R);
    CK(R.held == 0 && R.n_lost == 0u && R.n_shelved == 1u, "the partial A is shelved, not lost (lost %u shelved %u)",
       R.n_lost, R.n_shelved);
    /* (v1 reset an arrival counter here; v2 places a row by its CRC and position, so it has none) */

    /* a late row of A is refused by B's CRC (it lands on A's shelf); message B reassembles cleanly */
    cbstash_push(f, mkframe(f,CTLB_FP_RATE12,vb[2],CTLB_BLK_LEN));
    for (i=0;i<nb;i++) cbstash_push(f, mkframe(f,CTLB_FP_RATE12,vbb[i],CTLB_BLK_LEN));
    CK(ctlb_rx_pump(&R) == 1, "★ B completes after the restart");
    CK(memcmp(R.buf, b, 36) == 0, "★ B is byte-identical — no bytes of A survived");
    CK(R.n_shelf == 1u, "A's late row was kept on the shelf (%u)", R.n_shelf);
    /* (S3) A's remaining rows bring it back from the shelf, whole */
    for (i=3;i<5u;i++) cbstash_push(f, mkframe(f,CTLB_FP_RATE12,vb[i],CTLB_BLK_LEN));
    CK(ctlb_rx_pump(&R) == 1 && memcmp(R.buf, a, 36) == 0, "★ A completes from the shelf, byte-identical");
}

/* 4. malformed inputs must be refused without corrupting state */
static void t_malformed(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], short_blk[4], m[12] = {0}; VB;
    memset(short_blk, 0x99, sizeof short_blk);
    (void)v2m(hdr, vb, m, 12, 1, 2, 1u, 0u);

    reset();
    /* a BLOCK shorter than 12 B must not be fed to the reassembler */
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    cbstash_push(f, mkframe(f, CTLB_FP_RATE12, short_blk, 4));
    CK(ctlb_rx_pump(&R) == 0, "a short block completes nothing");
    CK(R.held == 0, "★ a short block must NOT be accepted (held=%u)", R.held);

    /* a truncated HEADER must not arm reassembly */
    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, 6));
    ctlb_rx_pump(&R);
    CK(!R.active, "★ a short header must not arm reassembly");

    /* a header with a foreign DPF must not arm it either (0x02 unconfirmed is foreign; 0x03 is ours) */
    reset();
    hdr[0] = (uint8_t)((hdr[0] & 0xF0u) | CTLB_DPF_UNCONFIRMED);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    CK(!R.active && R.n_hdr == 0, "★ foreign DPF refused");

    /* a v1 control header (a radio not yet updated) is counted, never decoded */
    reset();
    ctlb_hdr_build(hdr, 1, 2, 3, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    CK(!R.active && R.n_oldver == 1u, "★ #146 a v1 control header counted oldver (%u)", R.n_oldver);
}

/* 6. The one live feed: lc77_note's `b` (b[0]=0x43, b[1]=FP, b[2]=len, body) goes through ctlb_rx_route77, which parks
 * data-class bursts and leaves everything else to the readers that own it. This is the whole of the stock RX delivery for
 * the transport (field 0x77 / TYPE 0x30, switched on FP & 0x0f) — see the unit banner. Inbound 0x43 is the SCT's TX
 * ready-for-next and must never reach the stash: a `20 43` frame has no FrameProperty, so the shape below with n < 2 is
 * exactly what one looks like. */
static void t_route77(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], pre[CTLB_CSBK_LEN], msg[30], junk[12];
    unsigned i, nb = V2NB(30);
    for (i = 0; i < 30; i++) msg[i] = (uint8_t)(0x60 + i);
    memset(junk, 0xEE, sizeof junk);

    /* the stock firmware's own train, in its order, as lc77_note would hand it up */
    reset();
    for (i = 0; i < CTLB_PREAMBLES; i++) {
        ctlb_preamble_build(pre, 7, 9, (uint8_t)((CTLB_PREAMBLES - i) + nb), 1);
        ctlb_rx_route77(f, mkframe(f, CTLB_FP_CSBK, pre, CTLB_CSBK_LEN));
    }
    CK(g_cbstash_push_n == 0, "★ preambles are NOT parked (they are CSBKs, not ours to reassemble): %u", g_cbstash_push_n);
    v2hdr(hdr, 7, 9, nb, 1);
    ctlb_rx_route77(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    CK(g_cbstash_push_n == 1, "the header is parked");
    for (i = 0; i < nb; i++) { v2blk(blk, hdr, msg, 30, i);
                               ctlb_rx_route77(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    CK(g_cbstash_push_n == 1u + nb, "every block parked: %u", g_cbstash_push_n);
    CK(ctlb_rx_pump(&R) == 1, "★ the message reassembles from the 0x77 feed");
    CK(memcmp(R.buf, msg, 30) == 0, "payload intact");
    CK(g_ctlb_rx_notours == 0, "nothing foreign reached the pump through the router: %u", g_ctlb_rx_notours);

    /* what lc77_note ALSO carries, and the router must leave alone */
    reset();
    ctlb_rx_route77(f, mkframe(f, CTLB_T_PI, junk, 10));        /* PI header (FLCO 0) */
    ctlb_rx_route77(f, mkframe(f, CTLB_T_VOICE_LC, junk, 9));   /* voice LC header */
    ctlb_rx_route77(f, mkframe(f, 0x11u, junk, 9));             /* voice LC header, high nibble set */
    ctlb_rx_route77(f, mkframe(f, CTLB_T_TERM, junk, 9));       /* terminator */
    ctlb_rx_route77(f, mkframe(f, 0x1Fu, junk, 2));             /* the 1f keyid:alg burst */
    ctlb_rx_route77(f, mkframe(f, 0x17u, junk, 12));            /* type 7 with the VOICE bit */
    CK(g_cbstash_push_n == 0 && g_cbstash_n == 0, "★ none of the voice/LC family is parked: %u", g_cbstash_push_n);

    /* the ready-for-next shape: a bare ready-for-next has no FP byte at all */
    reset();
    f[0] = 0x43u;
    ctlb_rx_route77(f, 1);
    CK(g_cbstash_push_n == 0, "a `20 43` shaped frame is refused by the router");

    /* the two other stock block sizes classify as blocks too (the stock rate table) — parked, and the pump then wants the
     * matching length. This firmware never transmits them; this pins the classifier. */
    reset();
    { uint8_t big[24]; memset(big, 0x5A, sizeof big);
      ctlb_rx_route77(f, mkframe(f, CTLB_T_RATE1, big, 24));
      CK(g_cbstash_push_n == 1, "a rate-1 block is parked (classified as a block)"); }
}


/* the ARQ's receive half: who is owed an ACK, and an arriving Response */
static void t_arq(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[20];
    unsigned i, nb = V2NB(20);
    for (i=0;i<20;i++) msg[i]=(uint8_t)(0xC0+i);

    /* 1. an INDIVIDUAL confirmed message: owe its SOURCE an ACK, once, when it completes */
    reset();
    v2hdr(hdr, 0x001F3Bu, 0x008AD3u, nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(!g_ctlb_resp_due.pend, "nothing owed before the message completes");
    for (i=0;i<nb;i++){ v2blk(blk, hdr, msg, 20, i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "completes");
    CK(g_ctlb_resp_cand.pend && !g_ctlb_resp_due.pend, "★ #216 completion makes only a CANDIDATE — nothing owed yet");
    ctlb_resp_decide(1);                               /* the trust boundary says: authentic */
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 1 && !g_ctlb_resp_cand.pend, "★ an ACK is owed once authenticated");
    CK(g_ctlb_resp_due.dst == 0x008AD3u && g_ctlb_resp_due.src == 0x001F3Bu, "★ owed TO the source, FROM the dst");
    CK(g_ctlb_resp_due.cls == CTLB_RESP_ACK_CLS && g_ctlb_resp_due.typ == CTLB_RESP_ACK_TYP, "it is an ACK");
    CK(g_ctlb_resp_due_sap == (CTLB_SAP_V2 >> 4), "the answered message's SAP (v2's 10) is carried");
    CK(g_ctlb_resp_due.ns == 0, "N(S) 0 carried when the header says 0");

    /* 1b. the owed ACK echoes the sender's N(S) */
    reset();
    v2hdr(hdr, 0x001F3Bu, 0x008AD3u, nb, 0); ctlb_hdr_set_ns(hdr, 3);
    CK(hdr[9] == 0x38, "header byte9 = N(S)3<<4 | 8: %02x", hdr[9]);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb;i++){ v2blk(blk, hdr, msg, 20, i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1 && g_ctlb_resp_cand.ns == 3, "★ the candidate echoes N(S) 3 (got %u)", g_ctlb_resp_cand.ns);
    ctlb_resp_decide(0);                               /* the CMAC failed */
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_withheld == 1, "★ #216 a message that failed its CMAC is NOT ACKed (withheld)");

    /* 2. a group message: never answered (stock: group budget 0; many ACKs would collide) */
    reset();
    v2hdr(hdr, 0x000009u, 0x008AD3u, nb, 1);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb;i++){ v2blk(blk, hdr, msg, 20, i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "group message still delivered");
    CK(!g_ctlb_resp_due.pend && !g_ctlb_resp_cand.pend && g_ctlb_resp_due_n == 0, "★ a group message owes nothing");

    /* 3. a Response arrives mid-message: captured, and the reassembly in flight is untouched */
    reset();
    v2hdr(hdr, 0x001F3Bu, 0x008AD3u, nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    ctlb_resp_build(hdr, 0x008AD3u, 0x001F3Bu, 4, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 6);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(g_ctlb_resp_in.pend && g_ctlb_resp_rx == 1, "★ the Response is captured");
    CK(g_ctlb_resp_in.dst == 0x008AD3u && g_ctlb_resp_in.src == 0x001F3Bu && g_ctlb_resp_in.cls == 0, "as on the wire");
    CK(g_ctlb_resp_in.ns == 6, "★ the Response's echoed N(S) is captured: %u", g_ctlb_resp_in.ns);
    CK(R.active && R.k == nb - CTLB_V2_PAR - 1u && R.n_hdr == 1, "★ reassembly in flight untouched, the Response not a header");
}

/* two complete messages parked back to back: the pump must hand up the first before the second one's header resets the
 * reassembler (or message A would be lost). */
static void t_two_parked(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], a[12], b[12];
    unsigned nb = V2NB(12);
    for (unsigned i=0;i<12;i++){ a[i]=(uint8_t)(0xA0+i); b[i]=(uint8_t)(0xB0+i); }
    reset();
    v2hdr(hdr, 0x001234u, 0x00ABCDu, nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (unsigned i=0;i<2u;i++){ v2blk(blk, hdr, a, 12, i); cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    v2hdr(hdr, 0x001234u, 0x00BEEFu, nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (unsigned i=0;i<2u;i++){ v2blk(blk, hdr, b, 12, i); cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "first pump completes ONE message");
    CK(memcmp(R.buf, a, 12) == 0 && R.src == 0x00ABCDu, "★ message A is intact when handed up (not reset by B's header)");
    CK(ctlb_rx_pump(&R) == 1, "the next pump completes B");
    CK(memcmp(R.buf, b, 12) == 0 && R.src == 0x00BEEFu, "★ message B intact");
}

/* a message's end-of-call baseline is the 0x0d count when its last burst was parked — a 0x0d counted between the park and a
 * late pump must not be folded into the baseline (the reply would wait for an end of call already seen) */
static void t_eoc_stamp(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], a[12];
    unsigned nb = V2NB(12);
    for (unsigned i=0;i<12;i++) a[i]=(uint8_t)i;
    reset(); g_cd_0d_n = 5u;
    v2hdr(hdr, 0x001234u, 0x00ABCDu, nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (unsigned i=0;i<nb;i++){ v2blk(blk, hdr, a, 12, i); cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    g_cd_0d_n = 6u;                                  /* the asker's carrier drops BEFORE the console tick pumps */
    CK(ctlb_rx_pump(&R) == 1, "completes");
    CK(ctlb_msg_eoc0d() == 5u, "★ baseline is the count at the PARK (5), not at the pump (6): got %u", ctlb_msg_eoc0d());
}


/* 12. The receive log (#145): one entry per received over (split at a RXO_GAP_MS quiet gap) with what the router did with
 * each burst, a LOST entry for a part-built message dropped (S3: one a new header SHELVES is not lost; the one it pushes
 * off the shelf is), and this radio's own over closing the one being
 * received. After rxo_hold it records RXO_HOLD_MS more, then nothing. */
static void t_rxo(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[30];
    unsigned i, nb = V2NB(30), kr = (30u + 7u) / 8u;   /* v2 (#146): k = 4 rows complete it */
    const rxo_ent *e;
    for (i = 0; i < 30; i++) msg[i] = (uint8_t)(0x20 + i);
    reset(); rxo_reset(); k_ticks = 10000u;
    /* over 1: a header and its blocks, 60 ms apart, the second block flagged by the chip, then a burst refused for its slot
     * — each as lc77_note hands it up (the touch first, then the router) */
    v2hdr(hdr, 7, 9, nb, 1);
    rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i = 0; i < kr; i++) { k_ticks += 60u; v2blk(blk, hdr, msg, 30, i);
        rxo_touch(RXO_T_LC);
        ctlb_rx_route77(f, mkframe(f, (uint8_t)(i == 1u ? (CTLB_FP_RATE12 | CTLB_FP_FAILED) : CTLB_FP_RATE12), blk, CTLB_BLK_LEN)); }
    rxo_touch(RXO_T_LC); rxo_touch(RXO_T_SLOT);
    CK(ctlb_rx_pump(&R) == 1, "message 1 completes");
    CK(g_rxo_n == 0u, "an over still arriving is not yet an entry: %u", g_rxo_n);
    /* over 2, after a quiet gap: a header wanting nb blocks, two of them, then a new header (the first is replaced) */
    k_ticks += RXO_GAP_MS + 100u;
    v2hdr(hdr, 7, 9, nb, 1);
    rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i = 0; i < 2u; i++) { k_ticks += 60u; v2blk(blk, hdr, msg, 30, i);
        rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    ctlb_hdr_set_ns(hdr, 1u);                 /* ANOTHER message (a header naming the same one is a retry: its rows add up) */
    k_ticks += 60u; rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    CK(g_rxo_n == 1u, "★ S3: the first message is SHELVED, not lost — no LOST entry: %u entries", g_rxo_n);
    /* one row of the second, then a THIRD header: the second goes to the shelf and the first, part-built there, is lost */
    k_ticks += 60u; v2blk(blk, hdr, msg, 30, 0u);
    rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN));
    ctlb_hdr_set_ns(hdr, 2u);
    k_ticks += 60u; rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    rxo_tx(k_ticks, 0x42u, 10u, 10u, 100u, 225u, 41u);    /* this radio keys: the over being received ends */
    CK(g_rxo_n == 4u, "★ OVER 1, LOST, OVER 2, TX: %u entries", g_rxo_n);
    CK(g_rxbad_n == 0u, "★ overs that brought their header do not trip `sct tape rxbad`: %u", g_rxbad_n);
    e = &g_rxo[0];
    CK(e->ev == RXO_OVER && e->t == (uint16_t)(10000u >> 6), "★ entry 0 is over 1, at its first burst (ev %u)", e->ev);
    CK(e->v[1 + RXO_T_LC] == kr + 2u && e->v[1 + RXO_T_SLOT] == 1u, "over 1 bursts: lc %u (want %u) slot %u",
       e->v[1 + RXO_T_LC], kr + 2u, e->v[1 + RXO_T_SLOT]);
    CK(e->v[1 + RXO_T_HDR] == 1u && e->v[1 + RXO_T_BLK] == kr && e->v[1 + RXO_T_FLAG] == 1u && e->v[1 + RXO_T_BULK] == 0u
       && e->v[1 + RXO_T_DROP] == 0u, "over 1 classes: hdr %u blk %u flag %u bulk %u drop %u", e->v[1 + RXO_T_HDR],
       e->v[1 + RXO_T_BLK], e->v[1 + RXO_T_FLAG], e->v[1 + RXO_T_BULK], e->v[1 + RXO_T_DROP]);
    CK(e->v[0] == (uint8_t)((60u * kr) >> 6), "over 1 lasted %u x 64 ms", e->v[0]);
    (void)nb;
    e = &g_rxo[1];
    CK(e->ev == RXO_LOST && e->v[0] == 2u && e->v[1] == kr && e->v[3] == 0u, "★ the replaced message: held %u/%u seen %02x",
       e->v[0], e->v[1], e->v[3]);
    e = &g_rxo[2];
    CK(e->ev == RXO_OVER && e->v[1 + RXO_T_HDR] == 3u && e->v[1 + RXO_T_BLK] == 3u && e->v[1 + RXO_T_LC] == 6u,
       "★ over 2 is its own entry: hdr %u blk %u lc %u", e->v[1 + RXO_T_HDR], e->v[1 + RXO_T_BLK], e->v[1 + RXO_T_LC]);
    e = &g_rxo[3];
    CK(e->ev == RXO_TX && e->v[1] == 0x42u && e->v[5] == 225u / 8u && e->v[6] == 41u / 8u, "★ this radio's over: type %02x",
       e->v[1]);
    /* held: RXO_HOLD_MS more, then nothing */
    rxo_hold(); k_ticks += 1000u; rxo_tx(k_ticks, 0x43u, 1u, 1u, 0u, 0u, 0u);
    CK(g_rxo_n == 5u, "recording inside the hold: %u", g_rxo_n);
    k_ticks += RXO_HOLD_MS; rxo_touch(RXO_T_LC); rxo_tx(k_ticks, 0x44u, 1u, 1u, 0u, 0u, 0u);
    CK(g_rxo_n == 5u && !g_rxo_cur.open, "★ nothing recorded once the hold ran out: %u", g_rxo_n);
    rxo_reset();
    CK(g_rxo_n == 0u && rxo_on(), "a new pairing records again");
    /* an over of bursts with no header trips `sct tape rxbad` when it closes (#145); a 2-burst blip does not */
    rxo_reset(); g_rxbad_n = 0u; k_ticks += 1000u;
    { uint8_t blk2[CTLB_BLK_LEN]; unsigned j; memset(blk2, 0, sizeof blk2);
      for (j = 0; j < 2u; j++) { rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_RATE12, blk2, CTLB_BLK_LEN)); }
      k_ticks += RXO_GAP_MS + 100u; rxo_touch(RXO_T_LC);   /* closes the 2-burst over */
      CK(g_rxbad_n == 0u, "a 2-burst headerless blip is not a bad receive: %u", g_rxbad_n);
      for (j = 0; j < 3u; j++) { k_ticks += 60u; rxo_touch(RXO_T_LC); ctlb_rx_route77(f, mkframe(f, CTLB_FP_RATE12, blk2, CTLB_BLK_LEN)); }
      k_ticks += RXO_GAP_MS + 100u; rxo_touch(RXO_T_LC);   /* closes the headerless over */
      CK(g_rxbad_n == 1u, "★ a headerless over of bursts trips `sct tape rxbad`: %u", g_rxbad_n); }
    /* an over still open when the hold began stops counting with it (it used to keep counting for good) */
    rxo_reset(); k_ticks += 1000u;
    rxo_touch(RXO_T_LC); rxo_count(RXO_T_HDR);
    rxo_hold(); k_ticks += RXO_HOLD_MS + 1u;
    rxo_count(RXO_T_HDR); rxo_count(RXO_T_BLK);
    CK(g_rxo_cur.c[RXO_T_HDR] == 1u && g_rxo_cur.c[RXO_T_BLK] == 0u, "★ nothing counted into a held log: hdr %u blk %u",
       g_rxo_cur.c[RXO_T_HDR], g_rxo_cur.c[RXO_T_BLK]);
}

/* #172: the one live feed, end to end — preambles through ctlb_rx_route77, the header lost, the rows through the pump:
 * the message is named by its preambles and delivered; a broadcast owes no ACK, an individual message does */
static void t_pre77(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], pre[CTLB_CSBK_LEN], msg[30];
    unsigned i, a, nb = V2NB(30), got; uint32_t t_open = 0u;
    for (i = 0; i < 30; i++) msg[i] = (uint8_t)(0x31u + 3u * i);
    for (a = 0; a < 2u; a++) {                         /* a = 0: a broadcast; a = 1: to one radio */
        const int grp = a == 0u;
        reset();
        k_ticks = 20000u + 5000u * a; got = 0u;
        for (i = 0; i < CTLB_PREAMBLES; i++) {
            k_ticks += 60u;
            ctlb_preamble_build(pre, 9u, 0x0A0B0Cu, (uint8_t)((CTLB_PREAMBLES - i) + nb), grp);
            ctlb_rx_route77(f, mkframe(f, CTLB_FP_CSBK, pre, CTLB_CSBK_LEN));
        }
        CK(g_cbstash_push_n == 0u, "preambles are noted, never parked: %u", g_cbstash_push_n);
        v2hdr(hdr, 9u, 0x0A0B0Cu, nb, grp);           /* only to make the rows: the header itself is lost */
        for (i = 0; i < nb && !got; i++) {
            k_ticks += 60u; v2blk(blk, hdr, msg, 30, i);
            if (i == 0u) t_open = k_ticks;                /* the row that opens it */
            ctlb_rx_route77(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN));
            got += ctlb_rx_pump(&R);
        }
        CK(got == 1u && memcmp(R.buf, msg, 30) == 0, "★ %s with its header lost: delivered from the 0x77 feed",
           grp ? "a broadcast" : "an individual message");
        CK(R.how == CTLB_V2_PRE && R.n_pre == 1u && R.group == (uint8_t)grp && R.dst == 9u,
           "named by its preambles (how %u pre %u group %u dst %06x)", R.how, R.n_pre, R.group, (unsigned)R.dst);
        CK(grp ? !g_ctlb_resp_cand.pend
               : (g_ctlb_resp_cand.pend && g_ctlb_resp_cand.dst == 0x0A0B0Cu && g_ctlb_resp_cand.src == 9u),
           "%s (cand %u to %06x)", grp ? "a broadcast owes no ACK" : "★ an individual message owes its sender an ACK",
           g_ctlb_resp_cand.pend, (unsigned)g_ctlb_resp_cand.dst);
        CK(g_ctlb_rx_hdr_tk == t_open, "its ACK budget runs from the row that opened it (%u vs %u)",
           (unsigned)g_ctlb_rx_hdr_tk, (unsigned)t_open);
    }
}

int main(void)
{
    t_park(); t_pump(); t_hdr_tick(); t_flagged(); t_not_ours(); t_restart(); t_malformed(); t_route77(); t_arq(); t_two_parked(); t_eoc_stamp(); t_rxo(); t_pre77();

    if (fails) { printf("ctlburstrxhost: %d FAILED\n", fails); return 1; }
    printf("ctlburstrxhost: all checks passed (park %u x %u B)\n", CBSTASH_N, CBSTASH_PAY);
    return 0;
}

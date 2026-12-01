/* ctlburstrxhost — host self-check of the control-burst receive side (ctl_burst_rx.inc.c).
 *
 * The property this file exists for: a control message that vanishes must be attributable. sct_wait_drain eats every
 * inbound frame it reads (that is its job, and CHAN_D deliveries can be lost that way), so the park must never drop
 * silently — a full ring counts g_cbstash_drop, an oversized frame counts g_cbstash_trunc, and a burst that is not ours
 * counts g_ctlb_rx_notours. Every test below asserts a counter, not just an outcome. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ctl_burst.inc.c"
static uint16_t g_radio_rssi;   /* stub: ctlb_rx_route77 latches the per-message RSSI (mode_dmr.inc.c) */
static void rssi_trace_burst(void) { }   /* stub: the sampling trace lives in mode_dmr.inc.c */
static volatile uint32_t k_ticks;   /* stub: ctlb_service stamps its pump gap on the kernel tick (kernel.inc.c) */
static volatile uint32_t g_disp_tk[4];   /* stub: per-thread dispatch ticks (kernel.inc.c) */
static void con_sec_snap(void) { }   /* stub: console section ticks (kernel.inc.c) */
static uint16_t g_cd_0d_n;                /* the 0x0d end-of-call count (voice.inc.c in firmware) */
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
    g_cbstash_on=1; g_ctlb_blk_idx=0; g_ctlb_rx_msgs=g_ctlb_rx_notours=0;
    ctlb_rx_init(&R);
    memset(&g_ctlb_resp_in,0,sizeof g_ctlb_resp_in); memset(&g_ctlb_resp_due,0,sizeof g_ctlb_resp_due);
    memset(&g_ctlb_resp_cand,0,sizeof g_ctlb_resp_cand); g_ctlb_resp_withheld=0;
    g_ctlb_resp_rx=g_ctlb_resp_due_n=0; g_ctlb_resp_due_sap=0;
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

/* 2. end-to-end: header + blocks through the park and the pump */
static void t_pump(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[45];
    unsigned i, nb = ctlb_blocks_for(45);
    for (i=0;i<45;i++) msg[i]=(uint8_t)(i*5u+2u);

    reset();
    ctlb_hdr_build(hdr, 0x001234u, 0x00ABCDu, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    CK(ctlb_rx_pump(&R) == 0, "header alone completes nothing");
    CK(R.want == nb && R.active, "reassembly armed: want=%u", R.want);

    for (i=0;i<nb;i++){ ctlb_block_fill(blk, msg, 45, i);
                        cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "★ the message completes");
    CK(memcmp(R.buf, msg, 45) == 0, "★ reassembled byte-identically");
    CK(R.src == 0x00ABCDu && R.dst == 0x001234u, "addresses carried");
    CK(g_ctlb_rx_msgs == 1, "counted");

    /* all bursts parked before a single pump — the normal case, since the pump runs per service tick */
    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb && i<CBSTASH_N-1u;i++){ ctlb_block_fill(blk,msg,45,i);
                                          cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(g_cbstash_drop == 0, "no drops at this depth");
    (void)ctlb_rx_pump(&R);
    CK(R.got == i, "%u blocks in after one pump", R.got);
}

/* the message's header arrival survives a late pump: parked at tick 1000, blocks after, a stray Response (the peer's ACK)
 * after those, and the pump only runs at 2500 — the stamp is still 1000, not the pump, not the stray. */
static void t_hdr_tick(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[45], rsp[CTLB_HDR_LEN];
    unsigned i, nb = ctlb_blocks_for(45);
    for (i=0;i<45;i++) msg[i]=(uint8_t)(i*3u+1u);
    reset(); g_ctlb_rx_hdr_tk = 0;
    ctlb_hdr_build(hdr, 0x001234u, 0x00ABCDu, (uint8_t)nb, 0);
    k_ticks = 1000u; cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb;i++){ k_ticks += 60u; ctlb_block_fill(blk, msg, 45, i);
                        cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    memset(rsp, 0, sizeof rsp); rsp[0] = CTLB_DPF_RESPONSE;
    k_ticks += 240u; cbstash_push(f, mkframe(f, CTLB_FP_HEADER, rsp, CTLB_HDR_LEN));
    k_ticks = 2500u;
    CK(ctlb_rx_pump(&R) == 1, "the message completes");
    CK(ctl_msg_hdr_tick() == 1000u, "★ #246 its header's ARRIVAL tick is kept, not the pump's or the stray's (%u)", ctl_msg_hdr_tick());
}

/* FrameProperty bit 6 (the SCT's failed-validation mark), exactly as the stock burst decoder treats it: a flagged header is
 * refused (before the stock header handlers run) — incl. a Response; a flagged block is accepted (the stock block handler
 * reads only FP&0xf; the whole-message check judges) and recorded. */
static void t_flagged(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[45];
    unsigned i, nb = ctlb_blocks_for(45);
    uint32_t resp0;
    for (i=0;i<45;i++) msg[i]=(uint8_t)(i*3u+1u);
    reset(); g_ctlb_rx_hdr_flagged = 0;
    ctlb_hdr_build(hdr, 0x001234u, 0x00ABCDu, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, (uint8_t)(CTLB_FP_HEADER | CTLB_FP_FAILED), hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(!R.active && R.n_hdr == 0, "★ #230 a bit-6 HEADER does not start a message (stock case 6)");
    CK(g_ctlb_rx_hdr_flagged == 1, "★ #230 ...and is counted (hdrflag=%u)", g_ctlb_rx_hdr_flagged);
    resp0 = g_ctlb_resp_rx;
    ctlb_resp_build(hdr, 0x001234u, 0x00ABCDu, 0, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 0);
    cbstash_push(f, mkframe(f, (uint8_t)(CTLB_FP_HEADER | CTLB_FP_FAILED), hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(g_ctlb_resp_rx == resp0 && g_ctlb_rx_hdr_flagged == 2, "★ #230 a bit-6 RESPONSE is not taken as an ACK");
    /* a clean header, then the LAST block arrives flagged: accepted like stock, recorded in `flagged` */
    ctlb_hdr_build(hdr, 0x001234u, 0x00ABCDu, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb;i++){ ctlb_block_fill(blk, msg, 45, i);
        cbstash_push(f, mkframe(f, (uint8_t)(i == nb-1u ? (CTLB_FP_RATE12 | CTLB_FP_FAILED) : CTLB_FP_RATE12), blk, CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "★ #230 a bit-6 BLOCK is still accepted (as stock's receiver accepts it) — the message completes");
    CK(R.seen == (uint16_t)((1u<<nb)-1u), "all %u blocks seen (seen=0x%x)", nb, R.seen);
    CK(R.flagged == (uint16_t)(1u<<(nb-1u)), "★ #230 ...and ONLY the last is recorded flagged (flag=0x%x)", R.flagged);
    /* a fresh header clears the record */
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(R.flagged == 0 && R.active, "★ #230 a new message starts with a clean flag record");
}

/* 3. bursts that are not ours must be counted and must not disturb reassembly */
static void t_not_ours(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[24], junk[12];
    unsigned nb = ctlb_blocks_for(24);
    memset(msg,0x3C,sizeof msg); memset(junk,0xFF,sizeof junk);

    reset();
    ctlb_hdr_build(hdr, 1, 2, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);

    /* a VOICE burst arrives mid-message — it shares the ring and must be ignored entirely */
    cbstash_push(f, mkframe(f, 0x11u, junk, 9));            /* voice burst */
    cbstash_push(f, mkframe(f, CTLB_T_VOICE_LC, junk, 9));  /* voice LC header */
    cbstash_push(f, mkframe(f, CTLB_T_CSBK, junk, 10));     /* CSBK */
    cbstash_push(f, mkframe(f, 0x17u, junk, 12));           /* type 7 with the voice bit set */
    CK(ctlb_rx_pump(&R) == 0, "no message completed from foreign bursts");
    CK(g_ctlb_rx_notours == 4, "★ 4 foreign bursts counted, got %u", g_ctlb_rx_notours);
    CK(R.got == 0, "★ reassembly UNDISTURBED by foreign bursts (got=%u)", R.got);
    CK(R.active, "and still armed");

    /* now the real blocks complete it */
    for (unsigned i=0;i<nb;i++){ ctlb_block_fill(blk,msg,24,i);
                                 cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "completes after the foreign traffic");
    CK(memcmp(R.buf, msg, 24) == 0, "★ payload unaffected by the interleaved voice");
}

/* 3b. A restart: the far end re-sends its header mid-message. The partial must be discarded and the arrival counter reset,
 * or the new message's blocks land at stale indices and reassemble into garbage that the CMAC then rejects — a message
 * lost with no obvious cause. Tested on its own: every other test resets the whole module first. */
static void t_restart(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], a[36], b[36];
    unsigned i, nb = ctlb_blocks_for(36);
    for (i=0;i<36;i++){ a[i]=(uint8_t)(0x10+i); b[i]=(uint8_t)(0x80+i); }

    reset();
    ctlb_hdr_build(hdr, 1, 2, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    /* two blocks of message A arrive, then the far end restarts */
    for (i=0;i<2u;i++){ ctlb_block_fill(blk,a,36,i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    ctlb_rx_pump(&R);
    CK(R.got == 2, "two blocks of A in, got %u", R.got);
    CK(g_ctlb_blk_idx == 2, "arrival counter advanced to %u", g_ctlb_blk_idx);

    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));   /* RESTART */
    ctlb_rx_pump(&R);
    CK(R.got == 0 && R.seen == 0, "the partial A is discarded");
    CK(g_ctlb_blk_idx == 0, "★ the arrival counter must RESET, got %u", g_ctlb_blk_idx);

    /* message B now reassembles cleanly from index 0 */
    for (i=0;i<nb;i++){ ctlb_block_fill(blk,b,36,i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "★ B completes after the restart");
    CK(memcmp(R.buf, b, 36) == 0, "★ B is byte-identical — no bytes of A survived");
}

/* 4. malformed inputs must be refused without corrupting state */
static void t_malformed(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], short_blk[4];
    memset(short_blk, 0x99, sizeof short_blk);

    reset();
    /* a BLOCK shorter than 12 B must not be fed to the reassembler */
    ctlb_hdr_build(hdr, 1, 2, 2, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    cbstash_push(f, mkframe(f, CTLB_FP_RATE12, short_blk, 4));
    CK(ctlb_rx_pump(&R) == 0, "a short block completes nothing");
    CK(R.got == 0, "★ a short block must NOT be accepted (got=%u)", R.got);

    /* a truncated HEADER must not arm reassembly */
    reset();
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, 6));
    ctlb_rx_pump(&R);
    CK(!R.active, "★ a short header must not arm reassembly");

    /* a header with a foreign DPF must not arm it either (0x02 unconfirmed is foreign; 0x03 is ours) */
    reset();
    ctlb_hdr_build(hdr, 1, 2, 2, 0); hdr[0] = (uint8_t)((hdr[0] & 0xF0u) | CTLB_DPF_UNCONFIRMED);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    ctlb_rx_pump(&R);
    CK(!R.active && R.n_bad_hdr == 1, "★ foreign DPF refused and counted");
}

/* 6. The one live feed: lc77_note's `b` (b[0]=0x43, b[1]=FP, b[2]=len, body) goes through ctlb_rx_route77, which parks
 * data-class bursts and leaves everything else to the readers that own it. This is the whole of the stock RX delivery for
 * the transport (field 0x77 / TYPE 0x30, switched on FP & 0x0f) — see the unit banner. Inbound 0x43 is the SCT's TX
 * ready-for-next and must never reach the stash: a `20 43` frame has no FrameProperty, so the shape below with n < 2 is
 * exactly what one looks like. */
static void t_route77(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], pre[CTLB_CSBK_LEN], msg[30], junk[12];
    unsigned i, nb = ctlb_blocks_for(30);
    for (i = 0; i < 30; i++) msg[i] = (uint8_t)(0x60 + i);
    memset(junk, 0xEE, sizeof junk);

    /* the stock firmware's own train, in its order, as lc77_note would hand it up */
    reset();
    for (i = 0; i < CTLB_PREAMBLES; i++) {
        ctlb_preamble_build(pre, 7, 9, (uint8_t)((CTLB_PREAMBLES - i) + nb), 1);
        ctlb_rx_route77(f, mkframe(f, CTLB_FP_CSBK, pre, CTLB_CSBK_LEN));
    }
    CK(g_cbstash_push_n == 0, "★ preambles are NOT parked (they are CSBKs, not ours to reassemble): %u", g_cbstash_push_n);
    ctlb_hdr_build(hdr, 7, 9, (uint8_t)nb, 1);
    ctlb_rx_route77(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    CK(g_cbstash_push_n == 1, "the header is parked");
    for (i = 0; i < nb; i++) { ctlb_block_fill(blk, msg, 30, i);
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
    unsigned i, nb = ctlb_blocks_for(20);
    for (i=0;i<20;i++) msg[i]=(uint8_t)(0xC0+i);

    /* 1. an INDIVIDUAL confirmed message: owe its SOURCE an ACK, once, when it completes */
    reset();
    ctlb_hdr_build(hdr, 0x001F3Bu, 0x008AD3u, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(!g_ctlb_resp_due.pend, "nothing owed before the message completes");
    for (i=0;i<nb;i++){ ctlb_block_fill(blk,msg,20,i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "completes");
    CK(g_ctlb_resp_cand.pend && !g_ctlb_resp_due.pend, "★ #216 completion makes only a CANDIDATE — nothing owed yet");
    ctlb_resp_decide(1);                               /* the trust boundary says: authentic */
    CK(g_ctlb_resp_due.pend && g_ctlb_resp_due_n == 1 && !g_ctlb_resp_cand.pend, "★ an ACK is owed once authenticated");
    CK(g_ctlb_resp_due.dst == 0x008AD3u && g_ctlb_resp_due.src == 0x001F3Bu, "★ owed TO the source, FROM the dst");
    CK(g_ctlb_resp_due.cls == CTLB_RESP_ACK_CLS && g_ctlb_resp_due.typ == CTLB_RESP_ACK_TYP, "it is an ACK");
    CK(g_ctlb_resp_due_sap == (CTLB_HDR_SAP >> 4), "the answered message's SAP is carried");
    CK(g_ctlb_resp_due.ns == 0, "N(S) 0 carried when the header says 0");

    /* 1b. the owed ACK echoes the sender's N(S) */
    reset();
    ctlb_hdr_build(hdr, 0x001F3Bu, 0x008AD3u, (uint8_t)nb, 0); ctlb_hdr_set_ns(hdr, 3);
    CK(hdr[9] == 0x38, "header byte9 = N(S)3<<4 | 8: %02x", hdr[9]);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb;i++){ ctlb_block_fill(blk,msg,20,i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1 && g_ctlb_resp_cand.ns == 3, "★ the candidate echoes N(S) 3 (got %u)", g_ctlb_resp_cand.ns);
    ctlb_resp_decide(0);                               /* the CMAC failed */
    CK(!g_ctlb_resp_due.pend && g_ctlb_resp_withheld == 1, "★ #216 a message that failed its CMAC is NOT ACKed (withheld)");

    /* 2. a group message: never answered (stock: group budget 0; many ACKs would collide) */
    reset();
    ctlb_hdr_build(hdr, 0x000009u, 0x008AD3u, (uint8_t)nb, 1);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (i=0;i<nb;i++){ ctlb_block_fill(blk,msg,20,i); cbstash_push(f, mkframe(f,CTLB_FP_RATE12,blk,CTLB_BLK_LEN)); }
    CK(ctlb_rx_pump(&R) == 1, "group message still delivered");
    CK(!g_ctlb_resp_due.pend && !g_ctlb_resp_cand.pend && g_ctlb_resp_due_n == 0, "★ a group message owes nothing");

    /* 3. a Response arrives mid-message: captured, and the reassembly in flight is untouched */
    reset();
    ctlb_hdr_build(hdr, 0x001F3Bu, 0x008AD3u, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    ctlb_resp_build(hdr, 0x008AD3u, 0x001F3Bu, 4, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 6);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    (void)ctlb_rx_pump(&R);
    CK(g_ctlb_resp_in.pend && g_ctlb_resp_rx == 1, "★ the Response is captured");
    CK(g_ctlb_resp_in.dst == 0x008AD3u && g_ctlb_resp_in.src == 0x001F3Bu && g_ctlb_resp_in.cls == 0, "as on the wire");
    CK(g_ctlb_resp_in.ns == 6, "★ the Response's echoed N(S) is captured: %u", g_ctlb_resp_in.ns);
    CK(R.active && R.want == nb && R.n_bad_hdr == 0 && R.n_hdr == 1, "★ reassembly in flight untouched, not a bad header");
}

/* two complete messages parked back to back: the pump must hand up the first before the second one's header resets the
 * reassembler (or message A would be lost). */
static void t_two_parked(void)
{
    uint8_t f[40], hdr[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], a[12], b[12];
    unsigned nb = ctlb_blocks_for(12);
    for (unsigned i=0;i<12;i++){ a[i]=(uint8_t)(0xA0+i); b[i]=(uint8_t)(0xB0+i); }
    reset();
    ctlb_hdr_build(hdr, 0x001234u, 0x00ABCDu, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (unsigned i=0;i<nb;i++){ ctlb_block_fill(blk, a, 12, i); cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    ctlb_hdr_build(hdr, 0x001234u, 0x00BEEFu, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (unsigned i=0;i<nb;i++){ ctlb_block_fill(blk, b, 12, i); cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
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
    unsigned nb = ctlb_blocks_for(12);
    for (unsigned i=0;i<12;i++) a[i]=(uint8_t)i;
    reset(); g_cd_0d_n = 5u;
    ctlb_hdr_build(hdr, 0x001234u, 0x00ABCDu, (uint8_t)nb, 0);
    cbstash_push(f, mkframe(f, CTLB_FP_HEADER, hdr, CTLB_HDR_LEN));
    for (unsigned i=0;i<nb;i++){ ctlb_block_fill(blk, a, 12, i); cbstash_push(f, mkframe(f, CTLB_FP_RATE12, blk, CTLB_BLK_LEN)); }
    g_cd_0d_n = 6u;                                  /* the asker's carrier drops BEFORE the console tick pumps */
    CK(ctlb_rx_pump(&R) == 1, "completes");
    CK(ctlb_msg_eoc0d() == 5u, "★ baseline is the count at the PARK (5), not at the pump (6): got %u", ctlb_msg_eoc0d());
}

int main(void)
{
    t_park(); t_pump(); t_hdr_tick(); t_flagged(); t_not_ours(); t_restart(); t_malformed(); t_route77(); t_arq(); t_two_parked(); t_eoc_stamp();

    if (fails) { printf("ctlburstrxhost: %d FAILED\n", fails); return 1; }
    printf("ctlburstrxhost: all checks passed (park %u x %u B)\n", CBSTASH_N, CBSTASH_PAY);
    return 0;
}

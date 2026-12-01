/* ctlbursthost — host self-check of the DMR data-burst control transport (ctl_burst.inc.c).
 *
 * Proves the header layout, the segmentation arithmetic, the burst wrapper and the reassembly state machine with no
 * hardware. The constants themselves are gated separately against the D878 image by check_data_burst.py — this file
 * tests the logic built on them. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ctl_burst.inc.c"

static int fails;
#define CK(c, ...) do{ if(!(c)){ printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); fails++; } }while(0)

/* 1. the constants must be the D878's, not something plausible */
static void t_constants(void)
{
    CK(CTLB_FIELD     == 0x43u, "burst field must be 0x43, got 0x%02x", CTLB_FIELD);
    CK(CTLB_FP_HEADER == 0x06u, "data-header FrameProperty must be 0x06, got 0x%02x", CTLB_FP_HEADER);
    CK(CTLB_FP_RATE12 == 0x07u, "rate-1/2 FrameProperty must be 0x07, got 0x%02x", CTLB_FP_RATE12);
    CK(CTLB_HDR_LEN   == 10u,   "header DataLength must be 10, got %u", CTLB_HDR_LEN);
    CK(CTLB_BLK_LEN   == 12u,   "rate-1/2 block must be 12 B, got %u", CTLB_BLK_LEN);
    /* the data class: FrameProperty bits 5-4 must be 00, or the SCT treats it as VOICE */
    CK((CTLB_FP_HEADER & 0x30u) == 0, "header must be DATA class (bits 5-4 clear)");
    CK((CTLB_FP_RATE12 & 0x30u) == 0, "blocks must be DATA class (bits 5-4 clear)");
}

/* 2. header build/parse — every field, and the exact byte positions the D878 uses */
static void t_header(void)
{
    uint8_t h[CTLB_HDR_LEN];
    uint32_t dst, src; uint8_t blocks, group;

    ctlb_hdr_build(h, 0x123456u, 0xABCDEFu, 4, 0);
    CK((h[0] & 0x0Fu) == CTLB_DPF_CONFIRMED, "DPF byte0 = 0x%02x (confirmed 0x3)", h[0]);
    CK((h[0] & CTLB_HDR_A) == CTLB_HDR_A, "A (response-requested) bit set for confirmed, byte0=0x%02x", h[0]);
    CK((h[0] & 0x80u) == 0, "individual call clears G/I");
    CK(h[1] == CTLB_HDR_SAP, "SAP byte1 = 0x%02x (SAP nibble; POC set by the sender)", h[1]);
    CK(h[2]==0x12 && h[3]==0x34 && h[4]==0x56, "dest at bytes 2-4: %02x %02x %02x", h[2],h[3],h[4]);
    CK(h[5]==0xAB && h[6]==0xCD && h[7]==0xEF, "src at bytes 5-7: %02x %02x %02x", h[5],h[6],h[7]);
    CK(h[8] == (0x80u | 4u), "blocks-to-follow = 0x80|count (stock 0x84 for 4), got 0x%02x", h[8]);

    CK(ctlb_hdr_parse(h, &dst, &src, &blocks, &group) == 1, "parses");
    CK(dst == 0x123456u && src == 0xABCDEFu, "round-trip addresses %06x/%06x", dst, src);
    CK(blocks == 4u && group == 0u, "round-trip blocks=%u group=%u", blocks, group);

    ctlb_hdr_build(h, 0xFFFFFFu, 1u, 1, 1);
    CK((h[0] & 0x80u) != 0, "group call sets G/I");
    CK(ctlb_hdr_parse(h, &dst, &src, &blocks, &group) && group == 1u, "group round-trips");
    CK(dst == 0xFFFFFFu, "the 24-bit broadcast address survives, got %06x", dst);

    /* a foreign DPF must be refused, not parsed with our layout assumed (0x03 confirmed is ours) */
    ctlb_hdr_build(h, 1, 2, 1, 0);
    h[0] = (uint8_t)((h[0] & 0xF0u) | CTLB_DPF_UNCONFIRMED);   /* DPF 2 = unconfirmed, not ours */
    CK(ctlb_hdr_parse(h, &dst, &src, &blocks, &group) == 0, "a foreign DPF must be refused");

    /* nonsense block counts must be refused, not trusted */
    ctlb_hdr_build(h, 1, 2, 1, 0); h[8] = 0;            /* 0 blocks */
    CK(ctlb_hdr_parse(h, &dst, &src, &blocks, &group) == 0, "0 blocks refused");
    ctlb_hdr_build(h, 1, 2, 1, 0); h[8] = (uint8_t)(0x80u | 63u);
    CK(ctlb_hdr_parse(h, &dst, &src, &blocks, &group) == 0,
       "63 blocks exceeds our buffer and must be refused");
}

/* 3. segmentation arithmetic — the boundaries are where this goes wrong */
static void t_segment(void)
{
    /* CONFIRMED data: 10 payload octets/block + the SCT's 4-octet CRC-32; blocks = ceil((len+4)/10) */
    struct { unsigned len, want; } C[] = {
        {1,1},{6,1},{7,2},{16,2},{17,3},
        {29,4},   /* presence beacon */
        {45,5},   /* pairing frame  */
        {76,8},   /* the buffer exactly (8*10 - 4 CRC) */
    };
    for (unsigned i = 0; i < sizeof C / sizeof C[0]; i++)
        CK(ctlb_blocks_for(C[i].len) == C[i].want,
           "blocks_for(%u) = %u, want %u", C[i].len, ctlb_blocks_for(C[i].len), C[i].want);
    CK(ctlb_blocks_for(CTLB_MAX_MSG) <= CTLB_MAX_BLOCKS, "the max message must fit the buffer");

    /* CONFIRMED block body = {DBSN<<1, 0, 10 payload}; the tail must be ZERO-padded, not stack rubbish */
    uint8_t msg[13], blk[CTLB_BLK_LEN];
    for (unsigned i = 0; i < 13; i++) msg[i] = (uint8_t)(i + 1);
    memset(blk, 0xAA, sizeof blk);
    ctlb_block_fill(blk, msg, 13, 1);                    /* block 1: DBSN=1, payload = msg[10..] */
    CK(blk[0] == (1u << 1), "block 1 DBSN<<1 in byte0, got 0x%02x", blk[0]);
    CK(blk[1] == 0u, "CRC-9 slot (byte1) zeroed for the SCT, got 0x%02x", blk[1]);
    CK(blk[2] == 11u && blk[3] == 12u && blk[4] == 13u, "payload = msg[10..12] (11 12 13)");
    for (unsigned i = 5; i < CTLB_BLK_LEN; i++)
        CK(blk[i] == 0u, "tail byte %u must be zero-padded, got 0x%02x", i, blk[i]);
    ctlb_block_fill(blk, msg, 13, 0);                    /* block 0: DBSN=0, payload = msg[0..9] */
    CK(blk[0] == 0u && blk[1] == 0u, "block 0 DBSN=0, CRC slot zeroed");
    for (unsigned i = 0; i < CTLB_CONF_PAY; i++)
        CK(blk[2 + i] == (uint8_t)(i + 1), "block 0 payload byte %u = %u", i, blk[2 + i]);
}

/* 4. the burst wrapper — the shape voice.inc.c already uses */
static void t_burst(void)
{
    uint8_t body[CTLB_BLK_LEN], out[32];
    unsigned n;
    for (unsigned i = 0; i < CTLB_BLK_LEN; i++) body[i] = (uint8_t)(0xF0u + i);
    memset(out, 0x5A, sizeof out);
    n = ctlb_burst(out, CTLB_FP_RATE12, body, CTLB_BLK_LEN);
    CK(n == 3u + CTLB_BLK_LEN, "burst length %u", n);
    CK(out[0] == 0x43u, "field byte");
    CK(out[1] == CTLB_FP_RATE12, "FrameProperty");
    CK(out[2] == CTLB_BLK_LEN, "DataLength");
    for (unsigned i = 0; i < CTLB_BLK_LEN; i++)
        CK(out[3 + i] == body[i], "body byte %u", i);
    CK(out[n] == 0x5A, "must not write past the burst");
}

/* 5. reassembly */
static void t_reassembly(void)
{
    ctlb_rx r; uint8_t h[CTLB_HDR_LEN], blk[CTLB_BLK_LEN], msg[45];
    unsigned i, nb;
    for (i = 0; i < 45; i++) msg[i] = (uint8_t)(i * 7u + 3u);
    nb = ctlb_blocks_for(45);

    /* a block before any header is a stray, not a crash */
    ctlb_rx_init(&r);
    memset(blk, 0, sizeof blk);
    CK(ctlb_rx_block(&r, blk, 0) == 0, "stray block");
    CK(r.n_stray == 1 && r.got == 0, "counted, nothing stored");

    /* in-order */
    ctlb_rx_init(&r);
    ctlb_hdr_build(h, 0x0000AAu, 0x0000BBu, (uint8_t)nb, 0);
    CK(ctlb_rx_header(&r, h) == 1, "header accepted");
    CK(r.want == nb && r.active, "want=%u active=%u", r.want, r.active);
    for (i = 0; i < nb; i++) {
        ctlb_block_fill(blk, msg, 45, i);
        int done = ctlb_rx_block(&r, blk, i);
        CK(done == (i == nb - 1u), "done flag at block %u = %d", i, done);
    }
    CK(!r.active && r.n_done == 1, "complete");
    CK(memcmp(r.buf, msg, 45) == 0, "★ the reassembled message must be byte-identical");
    for (i = 45; i < ctlb_rx_len(&r); i++) CK(r.buf[i] == 0, "padding byte %u must be zero", i);
    CK(r.src == 0x0000BBu && r.dst == 0x0000AAu, "addresses carried through");

    /* out of order — the air does not promise order; the DBSN places each block correctly (nb=5) */
    ctlb_rx_init(&r); ctlb_rx_header(&r, h);
    { const unsigned ord[] = {4, 1, 3, 0, 2};
      for (i = 0; i < nb; i++) {
          ctlb_block_fill(blk, msg, 45, ord[i]);
          ctlb_rx_block(&r, blk, ord[i]);
      } }
    CK(r.n_done == 1 && memcmp(r.buf, msg, 45) == 0, "★ out-of-order reassembly must still match");

    /* a duplicate must not count toward completion */
    ctlb_rx_init(&r); ctlb_rx_header(&r, h);
    ctlb_block_fill(blk, msg, 45, 0);
    CK(ctlb_rx_block(&r, blk, 0) == 0, "first copy");
    CK(ctlb_rx_block(&r, blk, 0) == 0, "duplicate");
    CK(r.got == 1 && r.n_dup == 1, "★ a duplicate must not advance got (got=%u dup=%u)",
       r.got, r.n_dup);

    /* an out-of-range DBSN must be refused, never written past the buffer (the DBSN, not the idx arg, indexes a confirmed
     * block) */
    ctlb_rx_init(&r); ctlb_rx_header(&r, h);
    blk[0] = (uint8_t)(nb << 1);            /* DBSN == want */
    CK(ctlb_rx_block(&r, blk, 0) == 0, "DBSN == want refused");
    blk[0] = (uint8_t)(0x7Fu << 1);         /* DBSN == 127 */
    CK(ctlb_rx_block(&r, blk, 0) == 0, "wild DBSN refused");
    CK(r.n_overrun == 2, "counted, got %u", r.n_overrun);

    /* a second header abandons the first message rather than mixing them */
    ctlb_rx_init(&r); ctlb_rx_header(&r, h);
    ctlb_block_fill(blk, msg, 45, 0); ctlb_rx_block(&r, blk, 0);
    CK(r.got == 1, "one block in");
    CK(ctlb_rx_header(&r, h) == 1, "second header");
    CK(r.got == 0 && r.seen == 0, "★ a restart must discard the partial message");

    /* a malformed header must not start anything (DPF 0x02 unconfirmed is foreign to us) */
    ctlb_rx_init(&r);
    h[0] = (uint8_t)((h[0] & 0xF0u) | CTLB_DPF_UNCONFIRMED);
    CK(ctlb_rx_header(&r, h) == 0, "bad header refused");
    CK(!r.active && r.n_bad_hdr == 1, "counted, not active");
}

/* 6. end-to-end: segment then reassemble every length we care about */
static void t_roundtrip(void)
{
    const unsigned LENS[] = { 1, 10, 11, 29, 45, 76 };   /* confirmed capacity is CTLB_MAX_MSG = 76 */
    for (unsigned k = 0; k < sizeof LENS / sizeof LENS[0]; k++) {
        unsigned len = LENS[k], nb = ctlb_blocks_for(len), i;
        uint8_t msg[CTLB_MAX_MSG], h[CTLB_HDR_LEN], blk[CTLB_BLK_LEN];
        ctlb_rx r;
        for (i = 0; i < len; i++) msg[i] = (uint8_t)(i * 31u + k);
        ctlb_rx_init(&r);
        ctlb_hdr_build(h, 0x00FF01u, 0x00FF02u, (uint8_t)nb, 0);
        CK(ctlb_rx_header(&r, h) == 1, "len %u: header", len);
        for (i = 0; i < nb; i++) { ctlb_block_fill(blk, msg, len, i); ctlb_rx_block(&r, blk, i); }
        CK(r.n_done == 1, "len %u: completed", len);
        CK(memcmp(r.buf, msg, len) == 0, "★ len %u: round-trip must be byte-identical", len);
    }
}

/* 7. the classifier must agree with the stock firmware's own burst-type switch */
static void t_classify(void)
{
    uint8_t n;
    /* Literals, not the symbols under test: asserting with CTLB_T_HEADER would let a drift in that constant move the test
     * with the code, and injection would not catch it. */
    CK(CTLB_T_HEADER == 0x06u, "data-header type nibble must be 6, got 0x%02x", CTLB_T_HEADER);
    CK(CTLB_T_RATE12 == 0x07u, "rate-1/2 type nibble must be 7, got 0x%02x", CTLB_T_RATE12);
    CK(CTLB_T_RATE34 == 0x08u, "rate-3/4 type nibble must be 8, got 0x%02x", CTLB_T_RATE34);
    CK(CTLB_T_RATE1  == 0x0Au, "rate-1 type nibble must be 0x0a, got 0x%02x", CTLB_T_RATE1);
    /* and the TX/RX identity itself: one value, not two that happen to agree */
    CK(CTLB_T_HEADER == CTLB_FP_HEADER, "★ TX FrameProperty and RX type nibble must be ONE value");
    CK(CTLB_T_RATE12 == CTLB_FP_RATE12, "★ likewise for rate-1/2");
    /* ours */
    n = 0; CK(ctlb_classify(CTLB_T_HEADER, &n) == CTLB_C_HEADER && n == 10u, "header -> %u", n);
    n = 0; CK(ctlb_classify(CTLB_T_RATE12, &n) == CTLB_C_BLOCK  && n == 12u, "rate 1/2 -> %u", n);
    n = 0; CK(ctlb_classify(CTLB_T_RATE34, &n) == CTLB_C_BLOCK  && n == 18u, "rate 3/4 -> %u", n);
    n = 0; CK(ctlb_classify(CTLB_T_RATE1,  &n) == CTLB_C_BLOCK  && n == 24u, "rate 1 -> %u", n);
    /* not ours — these share the same burst ring and must be left strictly alone */
    CK(ctlb_classify(CTLB_T_PI,       0) == CTLB_C_OTHER, "PI header is not ours");
    CK(ctlb_classify(CTLB_T_VOICE_LC, 0) == CTLB_C_OTHER, "voice LC is not ours");
    CK(ctlb_classify(CTLB_T_TERM,     0) == CTLB_C_OTHER, "terminator is not ours");
    CK(ctlb_classify(CTLB_T_CSBK,     0) == CTLB_C_OTHER, "CSBK is not ours");
    CK(ctlb_classify(0x09u,           0) == CTLB_C_OTHER, "idle is not ours");
    CK(ctlb_classify(0x0Fu,           0) == CTLB_C_OTHER, "type 0x0f is not ours");
    /* The voice-class trap: 0x17 is type 7 with the voice bit set. Masking the nibble alone would classify a voice burst
     * as one of our data blocks and feed audio into the reassembler. */
    CK(ctlb_classify(0x17u, 0) == CTLB_C_OTHER, "★ 0x17 is VOICE class, not rate-1/2");
    CK(ctlb_classify(0x16u, 0) == CTLB_C_OTHER, "★ 0x16 is VOICE class, not a data header");
    CK(ctlb_classify(0x11u, 0) == CTLB_C_OTHER, "0x11 is the voice burst");
    /* bit 6 is set by stock's masks and must not change the classification */
    n = 0; CK(ctlb_classify((uint8_t)(CTLB_T_RATE12 | 0x40u), &n) == CTLB_C_BLOCK && n == 12u,
              "bit 6 must not affect classification");
}


/* the Response PDU, pinned to the stock firmware's layout — not just a round trip, which would pass for any self-consistent
 * encoding. */
static void t_response(void)
{
    uint8_t h[CTLB_HDR_LEN]; uint32_t d, s; uint8_t c, t, b, g;
    ctlb_resp_build(h, 0x105E6Fu, 0x107A8Bu, 0x4u, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 0u);
    CK(h[0] == 0x01, "byte0 = DPF 1, individual, A=0: %02x", h[0]);
    CK(h[1] == 0x40, "byte1 = SAP<<4: %02x", h[1]);
    CK(h[2] == 0x10 && h[3] == 0x5E && h[4] == 0x6F, "dst = the answered message's source");
    CK(h[5] == 0x10 && h[6] == 0x7A && h[7] == 0x8B, "src = us");
    CK(h[8] == 0x00, "no SACK block follows (stock's is dead code)");
    CK(h[9] == 0x08, "byte9 ACK = Class0<<6 | Type1<<3 = 0x08: %02x", h[9]);
    CK(ctlb_resp_parse(h, &d, &s, &c, &t) && d == 0x105E6Fu && s == 0x107A8Bu && c == 0 && t == 1, "parse inverts build");
    ctlb_resp_build(h, 1, 2, 4, CTLB_RESP_NACK_CLS, CTLB_RESP_NACK_TYP, 5u);
    CK(h[9] == (uint8_t)((1u << 6) | (1u << 3) | 5u), "NACK class/type + N(S): %02x", h[9]);
    /* the two header kinds must refuse each other: a Response is not a data header, and vice versa */
    CK(!ctlb_hdr_parse(h, &d, &s, &b, &g), "a data-header parse refuses a Response");
    ctlb_hdr_build(h, 1, 2, 3, 0);
    CK(!ctlb_resp_parse(h, &d, &s, &c, &t), "a Response parse refuses a data header");
}

int main(void)
{
    t_constants(); t_header(); t_segment(); t_burst(); t_reassembly(); t_roundtrip(); t_classify(); t_response();
    if (fails) { printf("ctlbursthost: %d FAILED\n", fails); return 1; }
    printf("ctlbursthost: all checks passed (hdr %u B, block %u B, max %u B / %u blocks)\n",
           CTLB_HDR_LEN, CTLB_BLK_LEN, CTLB_MAX_MSG, CTLB_MAX_BLOCKS);
    return 0;
}

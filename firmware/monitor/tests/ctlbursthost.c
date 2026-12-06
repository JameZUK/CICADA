/* ctlbursthost — host self-check of the DMR data-burst control transport (ctl_burst.inc.c).
 *
 * Proves the header layout, the segmentation arithmetic, the burst wrapper and the reassembly state machine with no
 * hardware. The constants themselves are gated separately against the D878 image by check_data_burst.py — this file
 * tests the logic built on them. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* every route records whether it said it was inside (inflight) while it held the park: ctlb_bulk_disarm waits on it */
static unsigned g_probe_n, g_probe_out;
#define CTLB_BULK_ROUTE_PROBE(b) (g_probe_n++, g_probe_out += (b)->inflight ? 0u : 1u)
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

/* 9. BULK (#129): self-checked units, the segment header, and the receive router that places a block by its CRC */
static uint8_t g_blob[CTLB_BULK_MAX];
#define SESS 0x3Cu
static uint8_t bulk_pat(unsigned i) { return (uint8_t)(i * 37u + (i >> 8) * 11u + 0x5Au); }
static void t_bulk_hdr(void)
{
    uint8_t h[CTLB_HDR_LEN], blk[CTLB_BLK_LEN];
    ctlb_bulk_tail bt = { g_blob, 1584u, SESS };
    unsigned i;
    for (i = 0; i < CTLB_BULK_MAX; i++) g_blob[i] = bulk_pat(i);
    CK(CTLB_BULK_NUNITS(1584u) == 198u && CTLB_BULK_NSEG(1584u) == 4u, "1584 B = 198 units in 4 segments");
    CK(ctlb_bulk_seg_units(1584u, 0) == 63u && ctlb_bulk_seg_units(1584u, 3) == 9u && ctlb_bulk_seg_units(1584u, 4) == 0u,
       "63 + 63 + 63 + 9 units");
    CK(ctlb_blocks_for(ctlb_bulk_seg_len(1584u, 0)) == 64u, "a full segment is 63 unit blocks + the SCT's CRC-32 block");
    CK(ctlb_bulk_bursts(&bt) == 4u + 64u * 3u + 10u, "bursts = 4 headers + 202 blocks (%u)", ctlb_bulk_bursts(&bt));
    CK(ctlb_bulk_bursts(0) == 0u, "no tail, no bursts");
    ctlb_bulk_hdr_build(h, 0x000009u, 0x107A8Bu, ctlb_bulk_seg_len(1584u, 3), 3u, 1);
    CK((h[0] & 0x0Fu) == CTLB_DPF_CONFIRMED && (h[0] & CTLB_HDR_A) == 0u, "confirmed data, A = 0");
    CK((h[1] & 0xF0u) == CTLB_SAP_BULK && (h[8] & 0x7Fu) == 10u && ((h[9] >> 4) & 7u) == 3u, "SAP 9, 10 blocks, N(S) 3");
    /* a unit block: DBSN, the 8 blob bytes, the CRC-16 over (session, segment, index, unit) */
    ctlb_bulk_block_fill(blk, &bt, 2u, 5u);
    CK(blk[0] == (5u << 1) && blk[1] == 0u, "DBSN 5, CRC-9 slot zero");
    CK(memcmp(blk + 2, g_blob + (2u * 63u + 5u) * 8u, 8) == 0, "unit 2*63+5 carries its 8 blob bytes");
    CK((((unsigned)blk[10] << 8) | blk[11]) == ctlb_bulk_crc(SESS, 2u, 5u, blk + 2), "its CRC-16 follows");
    CK(ctlb_bulk_crc(SESS, 2u, 5u, blk + 2) != ctlb_bulk_crc(SESS, 1u, 5u, blk + 2), "the CRC depends on the segment");
    CK(ctlb_bulk_crc(SESS, 2u, 5u, blk + 2) != ctlb_bulk_crc(SESS ^ 1u, 2u, 5u, blk + 2), "... and on the session");
    ctlb_bulk_block_fill(blk, &bt, 3u, 9u);
    { int z = 1; for (i = 2; i < CTLB_BLK_LEN; i++) z &= blk[i] == 0u; CK(z && blk[0] == (9u << 1), "past the units: the CRC-32 block, zeros"); }
    /* the last unit is zero-padded past the blob */
    { ctlb_bulk_tail t2 = { g_blob, 1583u, SESS };
      ctlb_bulk_block_fill(blk, &t2, 3u, 8u);
      CK(blk[2 + 7] == 0u && blk[2] == g_blob[197u * 8u], "the last unit is padded with zeros past the blob"); }
}

/* feed one burst the way lc77_note hands it: FrameProperty + body */
static ctlb_bulk_rx g_b;
static ctlb_bulk_park g_park;
static int feed(uint8_t fp, const uint8_t *body, unsigned len) { return ctlb_bulk_route(&g_b, fp, body, len, 1000u); }
static void bulk_reset(int armed, unsigned len)
{ memset(&g_b, 0, sizeof g_b); g_b.cur = CTLB_BULK_CUR_NONE; memset(&g_park, 0, sizeof g_park);
  g_park.len = (uint16_t)len; g_park.sess = SESS; g_b.park = armed ? &g_park : 0; }
/* air segment s: its header (unless lost), then blocks 0..units (the last is the CRC-32 block), except [lose_lo, lose_hi);
 * `hit` corrupts one byte of block `hit_i` (or none when hit_i is -1) */
static void air_seg(unsigned s, unsigned len, uint8_t sess, int hdr, unsigned lose_lo, unsigned lose_hi, int hit_i, unsigned hit_byte)
{
    uint8_t h[CTLB_HDR_LEN], blk[CTLB_BLK_LEN];
    ctlb_bulk_tail bt = { g_blob, len, sess };
    unsigned nb = ctlb_blocks_for(ctlb_bulk_seg_len(len, s)), i;
    ctlb_bulk_hdr_build(h, 9u, 0x107A8Bu, ctlb_bulk_seg_len(len, s), s, 1);
    if (hdr) CK(feed(CTLB_FP_HEADER, h, CTLB_HDR_LEN) == 1, "a bulk header is the router's");
    for (i = 0; i < nb; i++) {
        if (i >= lose_lo && i < lose_hi) continue;
        ctlb_bulk_block_fill(blk, &bt, s, i);
        if ((int)i == hit_i) blk[hit_byte] ^= 0x04u;
        (void)feed((uint8_t)(CTLB_FP_RATE12 | CTLB_FP_FAILED), blk, CTLB_BLK_LEN);   /* marked, like the bench: no verdict */
    }
}
static void air_all(unsigned len, uint8_t sess) { unsigned s; for (s = 0; s < CTLB_BULK_NSEG(len); s++) air_seg(s, len, sess, 1, 0, 0, -1, 0); }
static int park_is_blob(unsigned len)
{   /* every parked unit holds the blob's bytes (zeros past its end) */
    unsigned u, j;
    for (u = 0; u < CTLB_BULK_NUNITS(len); u++) {
        if (!ctlb_bulk_seen(&g_park, u)) continue;
        for (j = 0; j < CTLB_BULK_UNIT; j++)
            if (g_park.unit[u][j] != (u * 8u + j < len ? g_blob[u * 8u + j] : 0u)) return 0;
    }
    return 1;
}
static void t_bulk_route(void)
{
    const unsigned L = 1584u;
    uint8_t ch[CTLB_HDR_LEN], cb[CTLB_BLK_LEN], term[9] = {0}, msg[20];
    unsigned i;
    for (i = 0; i < 20u; i++) msg[i] = (uint8_t)(0xC0u + i);

    /* unarmed: a train's blocks are the router's (never the stash's), a block outside a train goes to the stash */
    bulk_reset(0, L);
    air_all(L, SESS);
    CK(g_b.hdr == 4u && g_b.blk == 0u, "unarmed: 4 headers seen, nothing parked (hdr %u blk %u)", g_b.hdr, g_b.blk);
    CK(feed(CTLB_T_TERM, term, 9u) == 0 && g_b.cur == CTLB_BULK_CUR_NONE, "the terminator ends the train");
    ctlb_block_fill(cb, msg, 20u, 0u);
    CK(feed(CTLB_FP_RATE12, cb, CTLB_BLK_LEN) == 0, "unarmed, outside a train: a block is the stash's");

    /* one whole airing parks every unit, in order: the park IS the blob */
    bulk_reset(1, L);
    air_all(L, SESS);
    CK(ctlb_bulk_have(&g_park) == 198u && g_b.blk == 198u && park_is_blob(L), "one airing: 198 units, the blob (have %u)", ctlb_bulk_have(&g_park));
    CK(g_b.tail == 4u && g_b.crcbad == 0u, "each segment's CRC-32 block counted as tail (%u), none bad (%u)", g_b.tail, g_b.crcbad);
    CK(g_b.flag == 202u, "the SCT's mark counted on every block (%u) and judged nothing", g_b.flag);
    CK(g_probe_n >= 206u && g_probe_out == 0u && g_b.inflight == 0u,
       "★ every route is marked inside while it holds the park (%u routes, %u unmarked) and clears it after (%u)",
       g_probe_n, g_probe_out, g_b.inflight);
    air_seg(1, L, SESS, 1, 0, 0, -1, 0);
    CK(g_b.dup == 63u && g_b.conflict == 0u, "a repeat airing of a segment is all duplicates (dup %u)", g_b.dup);

    /* a damaged block is dropped, not kept, and a later airing fills its place */
    bulk_reset(1, L);
    air_seg(0, L, SESS, 1, 0, 0, 7, 5);                     /* a payload byte of block 7 */
    air_seg(1, L, SESS, 1, 0, 0, 11, 10);                   /* a CRC byte of block 11 */
    air_seg(2, L, SESS, 1, 0, 0, 20, 0);                    /* the DBSN of block 20: it reads as block 18 */
    CK(g_b.crcbad == 3u, "★ three damaged blocks rejected (crcbad %u)", g_b.crcbad);
    CK(!ctlb_bulk_seen(&g_park, 7u) && !ctlb_bulk_seen(&g_park, 63u + 11u) && !ctlb_bulk_seen(&g_park, 126u + 20u) && park_is_blob(L),
       "★ none of them parked, everything parked is right");
    CK(ctlb_bulk_seen(&g_park, 126u + 21u), "the block after a wrong DBSN still lands: one block lost, not the segment");
    air_all(L, SESS);
    CK(ctlb_bulk_have(&g_park) == 198u && park_is_blob(L), "the next airing fills the three places");

    /* a lost segment header costs no block: the CRC finds the segment */
    bulk_reset(1, L);
    air_seg(0, L, SESS, 1, 0, 0, -1, 0);
    air_seg(1, L, SESS, 0, 0, 0, -1, 0);                    /* segment 1's header lost: the train still names 0 */
    CK(ctlb_bulk_have(&g_park) == 126u && park_is_blob(L) && g_b.moved == 63u, "★ segment 1 placed under segment 0's name (have %u, moved %u)", ctlb_bulk_have(&g_park), g_b.moved);
    CK(feed(CTLB_T_TERM, term, 9u) == 0, "the train ends");
    air_seg(2, L, SESS, 0, 0, 0, -1, 0);                    /* a header lost with no train open: armed, still placed */
    CK(ctlb_bulk_have(&g_park) == 189u && g_b.lone == 63u && park_is_blob(L), "★ a block outside any train is placed when armed (lone %u)", g_b.lone);

    /* control traffic is untouched: a control header + blocks go to the stash, before and after a bulk train */
    bulk_reset(1, L);
    ctlb_hdr_build(ch, 9u, 0x107A8Bu, 2u, 1);
    CK(feed(CTLB_FP_HEADER, ch, CTLB_HDR_LEN) == 0, "a control header is the stash's");
    ctlb_block_fill(cb, msg, 20u, 0u);
    CK(feed(CTLB_FP_RATE12, cb, CTLB_BLK_LEN) == 0, "a control block is the stash's (its CRC checks nowhere)");
    air_seg(0, L, SESS, 1, 0, 0, -1, 0);
    CK(feed(CTLB_FP_HEADER, ch, CTLB_HDR_LEN) == 0 && g_b.cur == CTLB_BULK_CUR_NONE, "a control header ends the train");
    CK(feed(CTLB_FP_RATE12, cb, CTLB_BLK_LEN) == 0, "and its blocks go to the stash again");
    { uint8_t rh[CTLB_HDR_LEN]; ctlb_resp_build(rh, 1, 2, 4, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 0u);
      CK(feed(CTLB_FP_HEADER, rh, CTLB_HDR_LEN) == 0, "a Response header is not bulk"); }

    /* another session's blob is never mixed in */
    bulk_reset(1, L);
    air_all(L, (uint8_t)(SESS ^ 0x81u));
    CK(ctlb_bulk_have(&g_park) == 0u && g_b.crcbad == 198u, "★ another session's 198 units all rejected (crcbad %u)", g_b.crcbad);

    /* accumulation: two airings that each lose different blocks complete the blob */
    bulk_reset(1, L);
    for (i = 0; i < 4u; i++) air_seg(i, L, SESS, 1, 10, 30, -1, 0);
    CK(ctlb_bulk_have(&g_park) == 198u - 20u * 3u - 0u, "airing 1 loses blocks 10..29 of each segment (have %u)", ctlb_bulk_have(&g_park));
    /* #139: WHICH units — the count and the first indices, in order (segment 0's 10..17 first) */
    { uint8_t m[8]; unsigned n = ctlb_bulk_missing(&g_park, m, sizeof m), k, inorder = 1;
      for (k = 0; k < 8u; k++) inorder = inorder && m[k] == (uint8_t)(10u + k);
      CK(n == 60u && inorder, "★ #139 the park lists what it lacks: %u units, first %u..%u", n, m[0], m[7]);
      CK(ctlb_bulk_missing(&g_park, m, 0u) == 60u, "a zero-length list still counts them"); }
    for (i = 0; i < 4u; i++) air_seg(i, L, SESS, 1, 40, 64, -1, 0);
    CK(ctlb_bulk_have(&g_park) == 198u && park_is_blob(L), "★ airing 2, losing others, completes it");
    { uint8_t m[8]; CK(ctlb_bulk_missing(&g_park, m, sizeof m) == 0u, "a whole park lacks nothing"); }

    /* a flagged or impossible header still opens a train (its N(S) is not trusted) */
    bulk_reset(1, L);
    { uint8_t h[CTLB_HDR_LEN]; ctlb_bulk_hdr_build(h, 9u, 0x107A8Bu, ctlb_bulk_seg_len(L, 0), 0u, 1);
      CK(feed((uint8_t)(CTLB_FP_HEADER | CTLB_FP_FAILED), h, CTLB_HDR_LEN) == 1 && g_b.hdr_flag == 1u && g_b.cur == CTLB_BULK_CUR_ANY, "flagged header: a train, segment unknown");
      air_seg(0, L, SESS, 0, 0, 0, -1, 0);
      CK(ctlb_bulk_have(&g_park) == 63u && g_b.moved == 63u, "its blocks still land by CRC (have %u)", ctlb_bulk_have(&g_park));
      ctlb_bulk_hdr_build(h, 9u, 0x107A8Bu, ctlb_bulk_seg_len(L, 0), 6u, 1);
      CK(feed(CTLB_FP_HEADER, h, CTLB_HDR_LEN) == 1 && g_b.hdr_bad == 1u, "N(S) 6 is no segment of a 1600-B blob"); }
}

int main(void)
{
    t_constants(); t_header(); t_segment(); t_burst(); t_reassembly(); t_roundtrip(); t_classify(); t_response(); t_bulk_hdr(); t_bulk_route();
    if (fails) { printf("ctlbursthost: %d FAILED\n", fails); return 1; }
    printf("ctlbursthost: all checks passed (hdr %u B, block %u B, max %u B / %u blocks)\n",
           CTLB_HDR_LEN, CTLB_BLK_LEN, CTLB_MAX_MSG, CTLB_MAX_BLOCKS);
    return 0;
}

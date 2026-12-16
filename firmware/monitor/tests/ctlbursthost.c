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
static uint32_t mon_irq_save(void){ return 0u; }              /* stub: IRQ guard (mon.h) — the preamble record is taken under it */
static void mon_irq_restore(uint32_t s){ (void)s; }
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

/* 2. header build — every field, and the exact byte positions the D878 uses (v2's parse: t_v2_header) */
static void t_header(void)
{
    uint8_t h[CTLB_HDR_LEN];
    uint32_t dst, src; unsigned k; uint8_t ns, group, resp;

    ctlb_hdr_build(h, 0x123456u, 0xABCDEFu, 4, 0);
    CK((h[0] & 0x0Fu) == CTLB_DPF_CONFIRMED, "DPF byte0 = 0x%02x (confirmed 0x3)", h[0]);
    CK((h[0] & CTLB_HDR_A) == CTLB_HDR_A, "A (response-requested) bit set for confirmed, byte0=0x%02x", h[0]);
    CK((h[0] & 0x80u) == 0, "individual call clears G/I");
    CK(h[1] == CTLB_HDR_SAP, "SAP byte1 = 0x%02x (SAP nibble; POC set by the sender)", h[1]);
    CK(h[2]==0x12 && h[3]==0x34 && h[4]==0x56, "dest at bytes 2-4: %02x %02x %02x", h[2],h[3],h[4]);
    CK(h[5]==0xAB && h[6]==0xCD && h[7]==0xEF, "src at bytes 5-7: %02x %02x %02x", h[5],h[6],h[7]);
    CK(h[8] == (0x80u | 4u), "blocks-to-follow = 0x80|count (stock 0x84 for 4), got 0x%02x", h[8]);

    ctlb_hdr_build(h, 0xFFFFFFu, 1u, 1, 1);
    CK((h[0] & 0x80u) != 0, "group call sets G/I");
    CK(h[2]==0xFF && h[3]==0xFF && h[4]==0xFF, "the 24-bit broadcast address survives: %02x %02x %02x", h[2],h[3],h[4]);

    /* the receive side parses only v2 (transport v2, #146): a foreign DPF and nonsense block counts on an otherwise
     * valid v2 header must be refused, not parsed with our layout assumed */
    ctlb_v2_hdr_build(h, 1, 2, 4u, 0u, 0, 1);
    CK(ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &group, &resp) == 1, "the unaltered v2 header parses (the control)");
    h[0] = (uint8_t)((h[0] & 0xF0u) | CTLB_DPF_UNCONFIRMED);   /* DPF 2 = unconfirmed, not ours */
    CK(ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &group, &resp) == 0, "a foreign DPF must be refused");
    ctlb_v2_hdr_build(h, 1, 2, 4u, 0u, 0, 1); h[8] = 0;            /* 0 blocks */
    CK(ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &group, &resp) == 0, "0 blocks refused");
    ctlb_v2_hdr_build(h, 1, 2, 4u, 0u, 0, 1); h[8] = (uint8_t)(0x80u | (CTLB_V2_BLOCKS(CTLB_V2_MAXK) + 1u));
    CK(ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &group, &resp) == 0,
       "more blocks than the largest v2 message exceeds the row store and must be refused");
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

    /* a v2 airing's blocks (#146) = {DBSN<<1, 0, 8 row bytes, CRC-16}; a short last row ZERO-padded, then the SCT's
     * CRC-32 block at DBSN 127 */
    uint8_t msg[13], blk[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN], pre[5];
    for (unsigned i = 0; i < 13; i++) msg[i] = (uint8_t)(i + 1);
    memset(blk, 0xAA, sizeof blk);
    CK(ctlb_v2_blocks(blk, msg, 13, 0x010203u, 1u, 0u) == CTLB_V2_BLOCKS(2u), "13 B = 2 rows + 3 parity + the CRC block");
    CK(blk[0][0] == 0u && blk[0][1] == 0u && blk[1][0] == (1u << 1), "rows at DBSN 0 and 1, the CRC-9 slot zeroed");
    for (unsigned i = 0; i < 8u; i++) CK(blk[0][2 + i] == (uint8_t)(i + 1), "row 0 byte %u = msg[%u]", i, i);
    CK(blk[1][2] == 9u && blk[1][6] == 13u && blk[1][7] == 0u && blk[1][9] == 0u, "row 1 = msg[8..12], zero-padded");
    CK(ctlb_row_crc(pre, ctlb_v2_pre(pre, 0x010203u, 1u, 2u, 1u), blk[1] + 2)
       == (uint16_t)((blk[1][10] << 8) | blk[1][11]), "row 1's CRC-16 binds (sender, N(S), k, its position)");
    CK(blk[5][0] == (uint8_t)(CTLB_V2_TAIL_DBSN << 1) && blk[5][11] == 0u, "the CRC-32 block: DBSN 127, zeros");
    CK(!ctlb_v2_blocks(blk, msg, 0, 1u, 0u, 0u) && !ctlb_v2_blocks(blk, msg, CTLB_MAX_MSG + 1u, 1u, 0u, 0u),
       "an empty or oversize message has no blocks");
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

/* 5. reassembly — transport v2's (#146): t_v2_* below */

/* 6. end-to-end: segment then reassemble every length we care about */
static void t_roundtrip(void)
{
    const unsigned LENS[] = { 1, 10, 11, 29, 45, 76 };   /* confirmed capacity is CTLB_MAX_MSG = 76 */
    for (unsigned k = 0; k < sizeof LENS / sizeof LENS[0]; k++) {
        unsigned len = LENS[k], nb = ctlb_blocks_for(len), i;
        uint8_t msg[CTLB_MAX_MSG], h[CTLB_HDR_LEN], blk[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
        ctlb_rx r; int ready = 0;
        (void)nb;
        for (i = 0; i < len; i++) msg[i] = (uint8_t)(i * 31u + k);
        ctlb_rx_init(&r);
        ctlb_v2_hdr_build(h, 0x00FF01u, 0x00FF02u, (len + 7u) / 8u, 3u, 0, 1);
        CK(ctlb_v2_rx_header(&r, h, 0u) == 1, "len %u: header", len);
        for (i = 0; i < ctlb_v2_blocks(blk, msg, len, 0x00FF02u, 3u, 0u); i++) if (ctlb_v2_rx_block(&r, blk[i], 0u)) ready = 1;
        CK(ready && ctlb_rx_complete(&r) && ctlb_rx_len(&r) >= len, "len %u: completed (%u B)", len, ctlb_rx_len(&r));
        CK(memcmp(r.buf, msg, len) == 0, "★ len %u: round-trip must be byte-identical", len);
        CK(r.dst == 0x00FF01u && r.src == 0x00FF02u && r.ns == 3u && r.resp, "len %u: the header's fields kept for the ACK", len);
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
    uint8_t h[CTLB_HDR_LEN]; uint32_t d, s; unsigned k; uint8_t c, t, n, g, r;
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
    CK(!ctlb_v2_hdr_parse(h, &d, &s, &k, &n, &g, &r), "a data-header parse refuses a Response");
    ctlb_hdr_build(h, 1, 2, 3, 0);
    CK(!ctlb_resp_parse(h, &d, &s, &c, &t), "a Response parse refuses a data header");
}

/* 9. BULK (#129): self-checked units, the segment header, and the receive router that places a block by its CRC */
static uint8_t g_blob[CTLB_BULK_MAX], g_par[CTLB_BULK_PARB];   /* the blob and its parity units (#160) */
#define SESS 0x3Cu
static uint8_t bulk_pat(unsigned i) { return (uint8_t)(i * 37u + (i >> 8) * 11u + 0x5Au); }
static void t_bulk_hdr(void)
{
    uint8_t h[CTLB_HDR_LEN], blk[CTLB_BLK_LEN];
    ctlb_bulk_tail bt = { g_blob, 1584u, SESS, g_par };
    unsigned i;
    for (i = 0; i < CTLB_BULK_MAX; i++) g_blob[i] = bulk_pat(i);
    CK(ctlb_bulk_par_make(g_blob, 1584u, g_par) == 0, "the parity units are made");
    CK(ctlb_bulk_par_make(g_blob, 0u, g_par) != 0 && ctlb_bulk_par_make(g_blob, CTLB_BULK_MAX + 1u, g_par) != 0
       && ctlb_bulk_par_make(0, 1584u, g_par) != 0, "a length the code cannot carry, or no data, makes none");
    CK(CTLB_BULK_NUNITS(1584u) == 198u && CTLB_BULK_TUNITS(1584u) == 230u && CTLB_BULK_NSEG(1584u) == 4u,
       "1584 B = 198 data + 32 parity units in 4 segments");
    CK(ctlb_bulk_seg_units(1584u, 0) == 63u && ctlb_bulk_seg_units(1584u, 3) == 41u && ctlb_bulk_seg_units(1584u, 4) == 0u,
       "63 + 63 + 63 + 41 units (the last: 9 data + 32 parity)");
    CK(ctlb_blocks_for(ctlb_bulk_seg_len(1584u, 0)) == 64u, "a full segment is 63 unit blocks + the SCT's CRC-32 block");
    CK(ctlb_bulk_bursts(&bt) == 4u + 64u * 3u + 42u, "bursts = 4 headers + 234 blocks (%u)", ctlb_bulk_bursts(&bt));
    CK(ctlb_bulk_bursts(0) == 0u, "no tail, no bursts");
    ctlb_bulk_hdr_build(h, 0x000009u, 0x107A8Bu, ctlb_bulk_seg_len(1584u, 3), 3u, 1);
    CK((h[0] & 0x0Fu) == CTLB_DPF_CONFIRMED && (h[0] & CTLB_HDR_A) == 0u, "confirmed data, A = 0");
    CK((h[1] & 0xF0u) == CTLB_SAP_BULK && (h[8] & 0x7Fu) == 42u && ((h[9] >> 4) & 7u) == 3u, "SAP 9, 42 blocks, N(S) 3");
    /* a unit block: DBSN, the 8 blob bytes, the CRC-16 over (session, segment, index, unit) */
    ctlb_bulk_block_fill(blk, &bt, 2u, 5u);
    CK(blk[0] == (5u << 1) && blk[1] == 0u, "DBSN 5, CRC-9 slot zero");
    CK(memcmp(blk + 2, g_blob + (2u * 63u + 5u) * 8u, 8) == 0, "unit 2*63+5 carries its 8 blob bytes");
    CK((((unsigned)blk[10] << 8) | blk[11]) == ctlb_bulk_crc(SESS, 2u, 5u, blk + 2), "its CRC-16 follows");
    CK(ctlb_bulk_crc(SESS, 2u, 5u, blk + 2) != ctlb_bulk_crc(SESS, 1u, 5u, blk + 2), "the CRC depends on the segment");
    CK(ctlb_bulk_crc(SESS, 2u, 5u, blk + 2) != ctlb_bulk_crc(SESS ^ 1u, 2u, 5u, blk + 2), "... and on the session");
    /* #160: past the data, the parity units — unit 198 is parity unit 0, checked like any unit */
    ctlb_bulk_block_fill(blk, &bt, 3u, 9u);
    CK(blk[0] == (9u << 1) && memcmp(blk + 2, g_par, 8) == 0, "★ #160 segment 3 block 9 is parity unit 0");
    CK((((unsigned)blk[10] << 8) | blk[11]) == ctlb_bulk_crc(SESS, 3u, 9u, blk + 2), "its CRC-16 follows, as a data unit's");
    ctlb_bulk_block_fill(blk, &bt, 3u, 40u);
    CK(memcmp(blk + 2, g_par + 31u * 8u, 8) == 0, "segment 3 block 40 is parity unit 31, the last");
    ctlb_bulk_block_fill(blk, &bt, 3u, 41u);
    { int z = 1; for (i = 2; i < CTLB_BLK_LEN; i++) z &= blk[i] == 0u; CK(z && blk[0] == (41u << 1), "past the units: the CRC-32 block, zeros"); }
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
    ctlb_bulk_tail bt = { g_blob, len, sess, g_par };
    unsigned nb = ctlb_blocks_for(ctlb_bulk_seg_len(len, s)), i;
    (void)ctlb_bulk_par_make(g_blob, len, g_par);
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
    { uint8_t vb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];          /* a control message's v2 row */
      ctlb_v2_blocks(vb, msg, 20u, 0x123456u, 0u, 0u); memcpy(cb, vb[0], CTLB_BLK_LEN); }
    CK(feed(CTLB_FP_RATE12, cb, CTLB_BLK_LEN) == 0, "unarmed, outside a train: a block is the stash's");

    /* one whole airing parks every unit, in order: the park IS the blob */
    bulk_reset(1, L);
    air_all(L, SESS);
    CK(ctlb_bulk_have(&g_park) == 230u && g_b.blk == 230u && park_is_blob(L) && ctlb_bulk_data_whole(&g_park),
       "one airing: 230 units, the blob whole as aired (have %u)", ctlb_bulk_have(&g_park));
    CK(ctlb_bulk_rebuild(&g_park) == 0 && park_is_blob(L), "a whole blob rebuilds nothing");
    CK(g_b.tail == 4u && g_b.crcbad == 0u, "each segment's CRC-32 block counted as tail (%u), none bad (%u)", g_b.tail, g_b.crcbad);
    CK(g_b.flag == 234u, "the SCT's mark counted on every block (%u) and judged nothing", g_b.flag);
    CK(g_probe_n >= 238u && g_probe_out == 0u && g_b.inflight == 0u,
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
    CK(ctlb_bulk_have(&g_park) == 230u && park_is_blob(L), "the next airing fills the three places");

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
    ctlb_v2_hdr_build(ch, 9u, 0x107A8Bu, 3u, 0u, 1, 1);                 /* control airs v2 (#146) */
    CK(feed(CTLB_FP_HEADER, ch, CTLB_HDR_LEN) == 0, "a control header is the stash's");
    { uint8_t vb[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
      ctlb_v2_blocks(vb, msg, 20u, 0x107A8Bu, 0u, 0u); memcpy(cb, vb[0], CTLB_BLK_LEN); }
    CK(feed(CTLB_FP_RATE12, cb, CTLB_BLK_LEN) == 0, "a control block is the stash's (its CRC checks nowhere)");
    air_seg(0, L, SESS, 1, 0, 0, -1, 0);
    CK(feed(CTLB_FP_HEADER, ch, CTLB_HDR_LEN) == 0 && g_b.cur == CTLB_BULK_CUR_NONE, "a control header ends the train");
    CK(feed(CTLB_FP_RATE12, cb, CTLB_BLK_LEN) == 0, "and its blocks go to the stash again");
    { uint8_t rh[CTLB_HDR_LEN]; ctlb_resp_build(rh, 1, 2, 4, CTLB_RESP_ACK_CLS, CTLB_RESP_ACK_TYP, 0u);
      CK(feed(CTLB_FP_HEADER, rh, CTLB_HDR_LEN) == 0, "a Response header is not bulk"); }

    /* another session's blob is never mixed in */
    bulk_reset(1, L);
    air_all(L, (uint8_t)(SESS ^ 0x81u));
    CK(ctlb_bulk_have(&g_park) == 0u && g_b.crcbad == 230u, "★ another session's 230 units all rejected (crcbad %u)", g_b.crcbad);

    /* accumulation: two airings that each lose different blocks complete the blob */
    bulk_reset(1, L);
    for (i = 0; i < 4u; i++) air_seg(i, L, SESS, 1, 10, 30, -1, 0);
    CK(ctlb_bulk_have(&g_park) == 230u - 20u * 4u, "airing 1 loses blocks 10..29 of each segment (have %u)", ctlb_bulk_have(&g_park));
    CK(ctlb_bulk_rebuild(&g_park) == -1 && !ctlb_bulk_data_whole(&g_park), "150 of 230: too few to rebuild, nothing written");
    /* #139: WHICH units — the count and the first indices, in order (segment 0's 10..17 first) */
    { uint8_t m[8]; unsigned n = ctlb_bulk_missing(&g_park, m, sizeof m), k, inorder = 1;
      for (k = 0; k < 8u; k++) inorder = inorder && m[k] == (uint8_t)(10u + k);
      CK(n == 80u && inorder, "★ #139 the park lists what it lacks: %u units, first %u..%u", n, m[0], m[7]);
      CK(ctlb_bulk_missing(&g_park, m, 0u) == 80u, "a zero-length list still counts them"); }
    for (i = 0; i < 4u; i++) air_seg(i, L, SESS, 1, 40, 64, -1, 0);
    CK(ctlb_bulk_have(&g_park) == 230u && park_is_blob(L), "★ airing 2, losing others, completes it");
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

static uint8_t blob_byte(unsigned at, unsigned arg) { return (uint8_t)(g_blob[at] ^ (arg ? 0x33u : 0u)); }
/* 9b. #160: the key blob's parity units — any 198 of the 230 rebuild it, in place; 197 do not */
static void t_bulk_par(void)
{
    const unsigned L = 1584u;
    unsigned i, s;
    for (i = 0; i < CTLB_BULK_MAX; i++) g_blob[i] = bulk_pat(i);

    /* 32 data units lost in one airing (10..19 of segments 0-2, and 0..1 of segment 3): exactly the parity's reach */
    bulk_reset(1, L);
    for (s = 0; s < 3u; s++) air_seg(s, L, SESS, 1, 10, 20, -1, 0);
    air_seg(3, L, SESS, 1, 0, 2, -1, 0);
    CK(ctlb_bulk_have(&g_park) == 198u && !ctlb_bulk_data_whole(&g_park), "198 of 230 parked, 32 of them parity (have %u)",
       ctlb_bulk_have(&g_park));
    CK(ctlb_bulk_rebuild(&g_park) == 32, "★ #160 the 32 lost data units are rebuilt from the parity");
    CK(ctlb_bulk_data_whole(&g_park) && park_is_blob(L), "★ #160 the park IS the blob: one airing completes it");
    CK(memcmp(g_park.unit, g_blob, L) == 0, "byte for byte");

    /* 33 lost: one past the reach — refused, nothing written, the next airing still completes it */
    bulk_reset(1, L);
    for (s = 0; s < 3u; s++) air_seg(s, L, SESS, 1, 10, 20, -1, 0);
    air_seg(3, L, SESS, 1, 0, 3, -1, 0);
    CK(ctlb_bulk_have(&g_park) == 197u && ctlb_bulk_rebuild(&g_park) == -1, "★ 197 of 230: refused");
    CK(!ctlb_bulk_seen(&g_park, 10u) && park_is_blob(L), "the refused rebuild wrote nothing and marked nothing");
    air_seg(0, L, SESS, 1, 0, 0, -1, 0);
    CK(ctlb_bulk_have(&g_park) >= 198u && ctlb_bulk_rebuild(&g_park) >= 0 && park_is_blob(L) && ctlb_bulk_data_whole(&g_park),
       "the next airing's units complete it");

    /* parity units lost too: what counts is any 198 — data and parity alike */
    bulk_reset(1, L);
    for (s = 0; s < 3u; s++) air_seg(s, L, SESS, 1, 0, 5, -1, 0);   /* 15 data units */
    air_seg(3, L, SESS, 1, 20, 37, -1, 0);                           /* 17 parity units (indices 20..36 of segment 3) */
    CK(ctlb_bulk_have(&g_park) == 198u && ctlb_bulk_rebuild(&g_park) == 15 && park_is_blob(L),
       "★ 15 data + 17 parity lost: rebuilt from the 198 that came");

    /* a wrong unit the CRC-16 let in rebuilds wrong data: the blob's trailer hash judges it (pq_trailer_ok), as for a
     * blob that arrived whole — the rebuild never claims more than the code can */
    bulk_reset(1, L);
    for (s = 0; s < 3u; s++) air_seg(s, L, SESS, 1, 10, 20, -1, 0);
    air_seg(3, L, SESS, 1, 0, 2, -1, 0);
    g_park.unit[198][3] ^= 0x10u;                                   /* parity unit 0, as if a CRC collision parked it */
    CK(ctlb_bulk_rebuild(&g_park) == 32 && !park_is_blob(L), "a wrong parity unit rebuilds wrong data (the trailer judges)");

    /* an unarmed park rebuilds nothing */
    { ctlb_bulk_park z; memset(&z, 0, sizeof z); CK(ctlb_bulk_rebuild(&z) == -1 && !ctlb_bulk_data_whole(&z), "a zero park: nothing");
      CK(ctlb_bulk_par_bad(&z, blob_byte, 0u) == 0u, "...and has no parity unit to judge"); }

    /* `ctl bulk`'s check of the parity units it parked, against the parity of the blob it expects (ctlb_bulk_par_bad) */
    bulk_reset(1, L);
    air_all(L, SESS);
    CK(ctlb_bulk_par_bad(&g_park, blob_byte, 0u) == 0u, "★ #160 one whole airing: every parked parity unit is what was aired");
    g_park.unit[198 + 5][0] ^= 0x01u; g_park.unit[198 + 31][7] ^= 0x80u;
    CK(ctlb_bulk_par_bad(&g_park, blob_byte, 0u) == ((1u << 5) | (1u << 31)), "★ #160 two wrong parity units named (%08x)",
       (unsigned)ctlb_bulk_par_bad(&g_park, blob_byte, 0u));
    CK(ctlb_bulk_par_bad(&g_park, blob_byte, 1u) != 0u, "a check against another blob finds them all wrong");
    bulk_reset(1, L);
    air_seg(3, L, SESS, 1, 9, 20, -1, 0);                           /* parity units 0..10 never parked */
    g_park.unit[198 + 3][2] ^= 0x10u;                               /* a wrong byte in a row that was never parked */
    CK(ctlb_bulk_par_bad(&g_park, blob_byte, 0u) == 0u, "a parity unit never parked is not judged");
}

/* ── transport v2 (#146): the block CRC, Reed-Solomon parity, fresh parity on retries, identity binding ───────── */
static uint32_t v2_rng = 146u;
static unsigned v2_rnd(void) { v2_rng = v2_rng * 1103515245u + 12345u; return (v2_rng >> 16) & 0x7FFFu; }

/* air one airing of msg into s: its header, then its blocks except those whose index in the airing is set in `drop` */
static int v2_air(ctlb_v2_rx *s, const uint8_t *msg, unsigned len, uint32_t src, uint8_t ns, unsigned air, uint32_t drop,
                  uint32_t now, int hdr)
{
    uint8_t h[CTLB_HDR_LEN], blk[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN];
    unsigned n = ctlb_v2_blocks(blk, msg, len, src, ns, air), i;
    int ready = 0;
    if (hdr) { ctlb_v2_hdr_build(h, 0x111111u, src, (len + 7u) / 8u, ns, 0, 1); ctlb_v2_rx_header(s, h, now); }
    for (i = 0; i < n; i++) if (!((drop >> i) & 1u) && ctlb_v2_rx_block(s, blk[i], now)) ready = 1;
    return ready;
}
static int v2_got(ctlb_v2_rx *s, const uint8_t *msg, unsigned len)
{
    uint8_t out[CTLB_V2_MAXK * CTLB_BULK_UNIT]; unsigned n = ctlb_v2_rx_decode(s, out), i;
    if (n < len) return 0;
    for (i = 0; i < n; i++) if (out[i] != (i < len ? msg[i] : 0u)) return 0;
    return 1;
}

static void t_v2_header(void)
{
    uint8_t h[CTLB_HDR_LEN]; uint32_t dst, src; unsigned k; uint8_t ns, grp, resp;
    ctlb_v2_hdr_build(h, 0x123456u, 0xABCDEFu, 7u, 5u, 0, 1);
    CK(ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &grp, &resp) && dst == 0x123456u && src == 0xABCDEFu && k == 7u
       && ns == 5u && !grp && resp, "a v2 header must read back its fields (k %u ns %u)", k, ns);
    CK((h[1] & 0xF0u) == CTLB_SAP_V2 && (h[8] & 0x7Fu) == CTLB_V2_BLOCKS(7u), "SAP 10, blocks-to-follow k + 4");
    ctlb_v2_hdr_build(h, 1u, 2u, 3u, 0u, 1, 0);
    CK(ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &grp, &resp) && grp && !resp, "group, no Response owed");
    ctlb_hdr_build(h, 1u, 2u, 7u, 0);
    CK(!ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &grp, &resp), "a v1 control header (SAP 4) is not v2");
    { ctlb_v2_rx s; ctlb_rx_init(&s);
      CK(ctlb_v2_rx_header(&s, h, 0u) == 0 && s.n_oldver == 1u, "a v1 control header is counted oldver"); }
    ctlb_v2_hdr_build(h, 1u, 2u, 3u, 0u, 0, 1); h[8] = (uint8_t)(0x80u | 4u);
    CK(!ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &grp, &resp), "blocks-to-follow below k = 1 is refused");
}

static void t_v2_rows(void)
{
    unsigned k, a, i, b, bad = 0u;
    for (k = 1u; k <= CTLB_V2_MAXK; k++) {
        uint8_t seen[128]; memset(seen, 0, sizeof seen);
        for (a = 0; a < CTLB_V2_AIRS; a++)
            for (i = 0; i < CTLB_V2_ROWS(k); i++) {
                const unsigned r = ctlb_v2_row(k, a, i);
                if (r >= k + CTLB_V2_NSYM(k) || seen[r]) bad++;
                seen[r] = 1u;
            }
        for (i = 0; i < CTLB_V2_ROWS(k); i++) if (ctlb_v2_row(k, CTLB_V2_AIRS, i) != ctlb_v2_row(k, 0u, i)) bad++;
        for (b = 0; b < k; b++) if (ctlb_v2_row(k, 0u, b) != b) bad++;
    }
    CK(!bad, "every row of the 5 airings is distinct and inside the code; the first airing starts with the data (%u bad)", bad);
}

/* every length 1..76, every airing loses 0..3 random blocks: the message is rebuilt from that one airing */
static void t_v2_roundtrip(void)
{
    unsigned len, t, wrong = 0u, rebuilt = 0u;
    for (len = 1u; len <= CTLB_MAX_MSG; len++)
        for (t = 0; t < 8u; t++) {
            uint8_t msg[CTLB_MAX_MSG]; ctlb_v2_rx s; uint32_t drop = 0u; unsigned i, nd = v2_rnd() % 4u, k = (len + 7u) / 8u;
            ctlb_rx_init(&s);
            for (i = 0; i < len; i++) msg[i] = (uint8_t)v2_rnd();
            while (nd) { unsigned p = v2_rnd() % CTLB_V2_ROWS(k); if (!((drop >> p) & 1u)) { drop |= 1u << p; nd--; } }
            if (!v2_air(&s, msg, len, 0x2A2A2Au, (uint8_t)(t & 7u), 0u, drop, 1000u, 1) || !v2_got(&s, msg, len)) wrong++;
            rebuilt = s.n_rebuilt;
            (void)rebuilt;
        }
    CK(!wrong, "lengths 1..76, 0..3 blocks lost in the airing: every message rebuilt from it (%u wrong)", wrong);
}

/* 4 of the first airing's 7 rows lost -> 3 held, not enough; the retry's 4 first blocks lost too -> 3 more, all NEW
 * (fresh parity) -> rebuilt. A retry that re-aired the first airing's rows would deliver only duplicates. */
static void t_v2_fresh(void)
{
    uint8_t msg[30]; ctlb_v2_rx s; unsigned i;
    ctlb_rx_init(&s);
    for (i = 0; i < sizeof msg; i++) msg[i] = (uint8_t)(i * 7u + 1u);
    CK(!v2_air(&s, msg, sizeof msg, 0x123456u, 3u, 0u, 0x0Fu, 1000u, 1) && s.held == 3u,
       "4 of 7 lost: 3 rows held, nothing to decode yet (held %u)", s.held);
    CK(v2_air(&s, msg, sizeof msg, 0x123456u, 3u, 1u, 0x0Fu, 8500u, 1) && s.n_retry == 1u && v2_got(&s, msg, sizeof msg),
       "the retry's fresh parity completes it (held %u, dup %u)", s.held, s.n_dup);
    CK(s.n_rebuilt == 1u, "it was rebuilt from parity rows");
}

/* a row of another message is refused by its CRC (another sender, another N(S)) — never held */
static void t_v2_identity(void)
{
    uint8_t a[24], b[24], h[CTLB_HDR_LEN], blk[CTLB_V2_BLOCKS(CTLB_V2_MAXK)][CTLB_BLK_LEN]; ctlb_v2_rx s; unsigned i, n;
    ctlb_rx_init(&s);
    for (i = 0; i < 24u; i++) { a[i] = (uint8_t)i; b[i] = (uint8_t)(0xF0u ^ i); }
    ctlb_v2_hdr_build(h, 1u, 0x0A0A0Au, 3u, 2u, 0, 1); ctlb_v2_rx_header(&s, h, 0u);
    n = ctlb_v2_blocks(blk, b, 24u, 0x0B0B0Bu, 2u, 0u);     /* same k and N(S), another sender */
    for (i = 0; i < n; i++) ctlb_v2_rx_block(&s, blk[i], 0u);
    CK(s.held == 0u && s.n_bad == 6u, "another sender's rows are refused (held %u bad %u)", s.held, s.n_bad);
    n = ctlb_v2_blocks(blk, b, 24u, 0x0A0A0Au, 6u, 0u);     /* same sender and k, another N(S) */
    for (i = 0; i < n; i++) ctlb_v2_rx_block(&s, blk[i], 0u);
    CK(s.held == 0u, "another message of the same sender is refused (held %u)", s.held);
    CK(v2_air(&s, a, 24u, 0x0A0A0Au, 2u, 0u, 0u, 0u, 0) && v2_got(&s, a, 24u), "its own rows are taken");
}

/* 2026-12-07's defect: a half-built message must never absorb a later one's blocks. A's header + 5 of its 10 rows; B's
 * header lost, its rows refused; B's next airing (with its header) is rebuilt as B — nothing of A in it. (S3: A is
 * shelved by B's header, not lost — t_v2_shelf brings it back.) */
static void t_v2_stale(void)
{
    uint8_t a[56], b[56]; ctlb_v2_rx s; unsigned i;
    ctlb_rx_init(&s);
    for (i = 0; i < 56u; i++) { a[i] = (uint8_t)(0x11u * i); b[i] = (uint8_t)(0x5Au + 3u * i); }
    v2_air(&s, a, 56u, 0x0C0C0Cu, 1u, 0u, 0x3E0u, 0u, 1);   /* 7 data rows + 3 parity; airing positions 5..9 lost */
    CK(s.held == 5u, "A part-built: 5 rows held (%u)", s.held);
    CK(!v2_air(&s, b, 56u, 0x0C0C0Cu, 2u, 0u, 0u, 3000u, 0) && s.held == 5u, "B's rows without its header: refused (held %u)", s.held);
    CK(v2_air(&s, b, 56u, 0x0C0C0Cu, 2u, 1u, 0u, 11000u, 1) && v2_got(&s, b, 56u), "★ B's next airing is rebuilt as B");
    CK(s.n_lost == 0u && s.n_shelved == 1u, "A shelved, not lost (lost %u shelved %u)", s.n_lost, s.n_shelved);
}

/* a retry after delivery (its sender missed the ACK) is built again — the control layer's replay window tells it */
static void t_v2_again(void)
{
    uint8_t m[12]; ctlb_v2_rx s; unsigned i;
    ctlb_rx_init(&s);
    for (i = 0; i < 12u; i++) m[i] = (uint8_t)(200u - i);
    CK(v2_air(&s, m, 12u, 0x777777u, 4u, 0u, 0u, 0u, 1) && v2_got(&s, m, 12u), "delivered");
    CK(v2_air(&s, m, 12u, 0x777777u, 4u, 1u, 0u, 7500u, 1) && v2_got(&s, m, 12u) && s.n_done == 2u,
       "its retry is delivered again (done %u)", s.n_done);
    CK(!v2_air(&s, m, 12u, 0x777777u, 4u, 2u, 0x1Fu, 15000u, 1) && s.held == 0u && s.n_tail >= 1u,
       "a retry with every row lost holds nothing (tail %u)", s.n_tail);
}

/* ── S3 (#146): the shelf, the expected identity, the pairing identity ─────────────────────────────────────────── */
static void fill(uint8_t *m, unsigned n, uint8_t seed) { unsigned i; for (i = 0; i < n; i++) m[i] = (uint8_t)(seed + 7u * i); }

/* A join's CONFIRM re-airs are interleaved with the master's handover messages (2026-12-07): a part-built CONFIRM must
 * survive another message's header and whole message, and come back — its rows from BOTH airings rebuild it. */
static void t_v2_shelf(void)
{
    uint8_t c[64], h[24]; ctlb_v2_rx s;
    const uint8_t PNS = (uint8_t)(CTLB_NS_PAIR | 3u);
    fill(c, 64u, 0x31u); fill(h, 24u, 0xA5u);
    ctlb_rx_init(&s);
    /* the CONFIRM (k=8, 11 rows): airing 0 keeps only 5 rows */
    CK(!v2_air(&s, c, 64u, 0x0D0D0Du, PNS, 0u, 0x03Fu, 0u, 1) && s.held == 5u, "CONFIRM airing 0: 5 of 8 rows (%u)", s.held);
    /* a handover message from the same sender, whole: delivered from the slot, the CONFIRM shelved */
    CK(v2_air(&s, h, 24u, 0x0D0D0Du, 4u, 0u, 0u, 2000u, 1) && v2_got(&s, h, 24u), "the handover message between is delivered");
    CK(s.n_shelved == 1u && s.n_lost == 0u && g_ctlb_v2_shelf.held == 5u, "the CONFIRM waited on the shelf (shelved %u lost %u held %u)",
       s.n_shelved, s.n_lost, g_ctlb_v2_shelf.held);
    /* CONFIRM airing 1, header and all: brought back; airing 1 alone (3 rows kept) could not rebuild it */
    CK(v2_air(&s, c, 64u, 0x0D0D0Du, PNS, 1u, 0x0FFu, 20000u, 1) && v2_got(&s, c, 64u),
       "★ the CONFIRM is rebuilt from the rows of both airings");
    CK(s.n_swap == 1u, "brought back from the shelf once (%u)", s.n_swap);
}

/* the shelved message's own ROWS (an airing whose header was lost) also land there, and complete it into the slot */
static void t_v2_shelf_rows(void)
{
    uint8_t c[64], h[24]; ctlb_v2_rx s; unsigned shelf0;
    const uint8_t PNS = (uint8_t)(CTLB_NS_PAIR | 3u);
    fill(c, 64u, 0x11u); fill(h, 24u, 0x77u);
    ctlb_rx_init(&s);
    (void)v2_air(&s, c, 64u, 0x0E0E0Eu, PNS, 0u, 0x03Fu, 0u, 1);              /* 5 rows held */
    (void)v2_air(&s, h, 24u, 0x0E0E0Eu, 4u, 0u, 0x07u, 1000u, 1);             /* a control message, part-built: it is in the slot */
    shelf0 = s.n_shelf;
    CK(v2_air(&s, c, 64u, 0x0E0E0Eu, PNS, 1u, 0u, 3000u, 0) && v2_got(&s, c, 64u), "★ header-less rows complete the shelved CONFIRM");
    CK(s.n_shelf > shelf0 && s.n_swap == 1u, "they were placed on the shelf (%u) and swapped in (%u)", s.n_shelf - shelf0, s.n_swap);
    CK(g_ctlb_v2_shelf.held == 3u && g_ctlb_v2_shelf.ns == 4u, "the control message now waits on the shelf (held %u ns %u)",
       g_ctlb_v2_shelf.held, g_ctlb_v2_shelf.ns);
}

/* the joiner knows the CONFIRM it waits for: rows of airings whose headers were ALL lost are placed by their CRC */
static void t_v2_expect(void)
{
    uint8_t c[64]; ctlb_v2_rx s;
    const uint8_t PNS = (uint8_t)(CTLB_NS_PAIR | 3u);
    fill(c, 64u, 0x5Cu);
    ctlb_rx_init(&s);
    CK(!v2_air(&s, c, 64u, 0x0F0F0Fu, PNS, 0u, 0u, 0u, 0), "no expectation: header-less rows are not placed");
    CK(s.n_stray >= 8u, "they were strays (%u)", s.n_stray);
    ctlb_rx_expect(&s, 0x0F0F0Fu, PNS, 8u, 1000u);
    CK(!v2_air(&s, c, 64u, 0x0F0F0Fu, PNS, 1u, 0x03Fu, 1500u, 0) && g_ctlb_v2_shelf.held == 5u, "expected: airing 1's rows kept (%u)",
       g_ctlb_v2_shelf.held);
    ctlb_rx_expect(&s, 0x0F0F0Fu, PNS, 8u, 30000u);                          /* still waiting: refreshes, keeps the rows */
    CK(g_ctlb_v2_shelf.held == 5u, "a later expectation keeps the rows held (%u)", g_ctlb_v2_shelf.held);
    CK(v2_air(&s, c, 64u, 0x0F0F0Fu, PNS, 2u, 0x0F8u, 60000u, 0) && v2_got(&s, c, 64u),
       "★ two header-less airings rebuild the expected CONFIRM");
    /* another sender's (or another kind's) rows never land in the expectation */
    ctlb_rx_init(&s); ctlb_rx_expect(&s, 0x0F0F0Fu, PNS, 8u, 0u);
    CK(!v2_air(&s, c, 64u, 0x0F0F0Eu, PNS, 0u, 0u, 10u, 0) && g_ctlb_v2_shelf.held == 0u, "another sender's rows: refused");
    CK(!v2_air(&s, c, 64u, 0x0F0F0Fu, (uint8_t)(CTLB_NS_PAIR | 2u), 0u, 0u, 20u, 0) && g_ctlb_v2_shelf.held == 0u,
       "another kind's rows: refused");
    /* an expectation that has aged past the hold is not used */
    ctlb_rx_init(&s); ctlb_rx_expect(&s, 0x0F0F0Fu, PNS, 8u, 0u);
    CK(!v2_air(&s, c, 64u, 0x0F0F0Fu, PNS, 0u, 0u, CTLB_V2_HOLD_MS + 1u, 0) && g_ctlb_v2_shelf.held == 0u, "an aged expectation: refused");
}

/* a pairing frame and a control message of the same sender, N(S) and length are DIFFERENT identities */
static void t_v2_pair(void)
{
    uint8_t m[40]; ctlb_v2_rx s;
    fill(m, 40u, 0x42u);
    ctlb_rx_init(&s);
    (void)v2_air(&s, m, 40u, 0x0A1B2Cu, (uint8_t)(CTLB_NS_PAIR | 2u), 0u, 0u, 0u, 1);   /* the header + a whole airing */
    ctlb_rx_init(&s);
    CK(!v2_air(&s, m, 40u, 0x0A1B2Cu, 2u, 0u, 0xFFu, 0u, 1) && s.held == 0u, "a control header N(S)=2 opens its own message");
    CK(!v2_air(&s, m, 40u, 0x0A1B2Cu, (uint8_t)(CTLB_NS_PAIR | 2u), 0u, 0u, 10u, 0) && s.held == 0u,
       "★ the pairing frame's rows do not check as the control message's (held %u)", s.held);
    { uint8_t h[CTLB_HDR_LEN]; uint32_t d, src; unsigned k; uint8_t ns, g, r;
      ctlb_v2_hdr_build(h, 1u, 0x0A1B2Cu, 5u, (uint8_t)(CTLB_NS_PAIR | 2u), 1, 0);
      CK((h[1] & 0xF0u) == CTLB_SAP_V2P && ctlb_v2_hdr_parse(h, &d, &src, &k, &ns, &g, &r) && ns == (CTLB_NS_PAIR | 2u),
         "a pairing header is SAP 11 and reads back its pairing N(S) (%02x)", ns); }
}

/* the shelf ranks a pairing frame over a control message: a control part-built message does not evict it */
static void t_v2_rank(void)
{
    uint8_t c[64], a[24], b[24]; ctlb_v2_rx s;
    const uint8_t PNS = (uint8_t)(CTLB_NS_PAIR | 3u);
    fill(c, 64u, 0x21u); fill(a, 24u, 0x90u); fill(b, 24u, 0x60u);
    ctlb_rx_init(&s);
    (void)v2_air(&s, c, 64u, 0x0C0C0Cu, PNS, 0u, 0x03Fu, 0u, 1);              /* CONFIRM part-built (5) */
    (void)v2_air(&s, a, 24u, 0x0C0C0Cu, 4u, 0u, 0x07u, 1000u, 1);             /* control A part-built; CONFIRM shelved */
    (void)v2_air(&s, b, 24u, 0x0C0C0Cu, 5u, 0u, 0x07u, 2000u, 1);             /* control B's header: A must not take the shelf */
    CK(g_ctlb_v2_shelf.ns == PNS && g_ctlb_v2_shelf.held == 5u && s.n_lost == 1u,
       "★ the CONFIRM keeps the shelf, control A is lost (shelf ns %02x held %u lost %u)", g_ctlb_v2_shelf.ns,
       g_ctlb_v2_shelf.held, s.n_lost);
    /* nor does a joiner's expectation of another identity evict it */
    ctlb_rx_expect(&s, 0x0C0C0Cu, (uint8_t)(CTLB_NS_PAIR | 2u), 8u, 3000u);
    CK(g_ctlb_v2_shelf.ns == PNS && g_ctlb_v2_shelf.held == 5u, "an expectation does not evict a pairing frame's rows");
}

/* #165: a joiner waiting on its peer places the rows of the peer's messages whose header was lost — as the ARQ's header
 * would have named them (to this radio, a Response owed) — and nobody else's */
static void t_v2_peer(void)
{
    uint8_t m[24], b[76], one[8], c[64], o[24]; ctlb_v2_rx s; unsigned put0;
    const uint32_t P = 0x0A0B0Cu, ME = 0x00D00Du, O = 0x0E0E0Eu;
    fill(m, 24u, 0x3Cu); fill(b, 76u, 0x5Au); fill(one, 8u, 0x81u); fill(c, 64u, 0x66u); fill(o, 24u, 0x19u);
    ctlb_rx_init(&s); ctlb_rx_expect_peer(0u, 0u, 0u);
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, 100u, 0) && s.n_stray >= 6u && s.n_nohdr == 0u,
       "no expectation: the peer's header-less rows are strays (%u)", s.n_stray);
    ctlb_rx_init(&s); ctlb_rx_expect_peer(P, ME, 1000u);
    CK(v2_air(&s, m, 24u, P, 2u, 0u, 0u, 1500u, 0) && v2_got(&s, m, 24u), "★ expected: the peer's header-less message is delivered");
    CK(s.src == P && s.dst == ME && s.ns == 2u && s.k == 3u && !s.group && s.resp && s.how == CTLB_V2_NOHDR && s.n_nohdr == 1u,
       "named as its header would have: src %06x dst %06x ns %u k %u group %u resp %u how %u nohdr %u",
       (unsigned)s.src, (unsigned)s.dst, s.ns, s.k, s.group, s.resp, s.how, s.n_nohdr);
    CK(v2_air(&s, m, 24u, P, 5u, 0u, 0x07u, 3000u, 0) && v2_got(&s, m, 24u) && s.par == 1u && s.ns == 5u,
       "★ every data row lost: opened by a parity row and rebuilt (par %u ns %u)", s.par, s.ns);
    CK(v2_air(&s, b, 76u, P, 6u, 0u, 0u, 4000u, 0) && v2_got(&s, b, 76u) && s.k == CTLB_V2_MAXK, "the longest message (k %u)", s.k);
    CK(v2_air(&s, one, 8u, P, 7u, 0u, 0u, 5000u, 0) && v2_got(&s, one, 8u) && s.k == 1u, "the shortest message (k %u)", s.k);
    {   const uint16_t n0 = s.n_nohdr;
        CK(!v2_air(&s, m, 24u, P ^ 1u, 2u, 0u, 0u, 6000u, 0) && s.n_nohdr == n0, "another sender's rows: never placed");
        CK(!v2_air(&s, c, 64u, P, (uint8_t)(CTLB_NS_PAIR | 3u), 0u, 0u, 7000u, 0) && s.n_nohdr == n0,
           "the peer's pairing frame: not by this search (the CONFIRM has its own expectation)"); }
    ctlb_rx_init(&s); ctlb_rx_expect_peer(P, ME, 0u);
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, CTLB_V2_HOLD_MS + 1u, 0) && s.n_nohdr == 0u, "an aged expectation: not used");
    ctlb_rx_init(&s); ctlb_rx_expect_peer(P, ME, 0u); ctlb_rx_expect_peer(0u, 0u, 0u);
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, 10u, 0) && s.n_nohdr == 0u, "a cleared expectation (the wizard ended): not used");
    ctlb_rx_init(&s); ctlb_rx_expect_peer(P, ME, 0u); ctlb_rx_drop_pair(&s);
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, 10u, 0) && s.n_nohdr == 0u, "a new pairing session drops the last one's peer");
    /* a part-built message of another sender in the slot is shelved, not lost, and still completes */
    ctlb_rx_init(&s); ctlb_rx_expect_peer(P, ME, 0u);
    (void)v2_air(&s, o, 24u, O, 1u, 0u, 0x3Eu, 100u, 1);                  /* its header + 1 of 3 rows */
    put0 = s.n_shelved;
    CK(v2_air(&s, m, 24u, P, 2u, 0u, 0u, 200u, 0) && v2_got(&s, m, 24u) && s.n_shelved == put0 + 1u && s.n_lost == 0u,
       "★ the peer's message opens over a part-built one, which waits on the shelf (put +%u lost %u)", s.n_shelved - put0, s.n_lost);
    CK(v2_air(&s, o, 24u, O, 1u, 1u, 0u, 300u, 0) && v2_got(&s, o, 24u), "and the shelved one completes from its next airing");
}

/* #165: a retry of the message just delivered whose header was lost (its sender missed the ACK) — a LATER airing's rows —
 * opens it again, so it is delivered and answered again; its own airing's parity rows, arriving after the pump delivered
 * it at the k-th row, are only late */
static void t_v2_again_nohdr(void)
{
    uint8_t m[40]; ctlb_v2_rx s; uint16_t late0, again0;
    fill(m, 40u, 0x4Du);
    ctlb_rx_init(&s); ctlb_rx_expect_peer(0u, 0u, 0u);
    CK(v2_air(&s, m, 40u, 0x0B0B0Bu, 3u, 0u, 0x1E0u, 0u, 1) && v2_got(&s, m, 40u), "delivered from airing 0's five data rows");
    late0 = s.n_late; again0 = s.n_again;
    (void)v2_air(&s, m, 40u, 0x0B0B0Bu, 3u, 0u, 0x01Fu, 100u, 0);          /* then airing 0's parity rows and its tail */
    CK(s.n_again == again0 && s.n_late == late0 + 4u && !s.active, "its own airing's parity rows are late (late +%u again +%u)",
       s.n_late - late0, s.n_again - again0);
    CK(v2_air(&s, m, 40u, 0x0B0B0Bu, 3u, 1u, 0u, 7500u, 0) && v2_got(&s, m, 40u), "★ a header-less retry (airing 1) is delivered again");
    CK(s.n_again == again0 + 1u && s.how == CTLB_V2_AGAIN && s.resp && !s.group && s.dst == 0x111111u,
       "opened again as it was (again +%u how %u resp %u group %u dst %06x)", s.n_again - again0, s.how, s.resp, s.group,
       (unsigned)s.dst);
}

/* #172: an over's preambles as the sender airs them (ctl_burst_tx.inc.c: preamble i says (CTLB_PREAMBLES - i) +
 * CTLB_V2_BLOCKS(k) bursts follow; ctlbursttxhost pins that), noted 60 ms apart from t0 — those in `drop` lost */
static void pre_air(uint32_t dst, uint32_t src, unsigned len, int group, uint32_t t0, uint32_t drop)
{
    uint8_t p[CTLB_CSBK_LEN]; unsigned i; const unsigned k = (len + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT;
    for (i = 0; i < CTLB_PREAMBLES; i++) {
        if ((drop >> i) & 1u) continue;
        ctlb_preamble_build(p, dst, src, (uint8_t)((CTLB_PREAMBLES - i) + CTLB_V2_BLOCKS(k)), group);
        ctlb_pre_note(p, CTLB_CSBK_LEN, t0 + 60u * i);
    }
}
static void pre_reset(ctlb_v2_rx *s) { ctlb_rx_init(s); ctlb_rx_expect_peer(0u, 0u, 0u); memset(&g_ctlb_pre, 0, sizeof g_ctlb_pre); }

/* #172: a message whose header was lost is named by its over's preambles — sender, addressee, group, and a length
 * bounded by the bursts-to-follow count — and delivered as its header would have opened it; nothing else is */
static void t_v2_preamble(void)
{
    uint8_t m[24], b[76], one[8], o[40]; ctlb_v2_rx s;
    const uint32_t P = 0x0A0B0Cu, G = 0x000009u, ME = 0x00D00Du, Q = 0x0E0E0Eu;
    fill(m, 24u, 0x3Cu); fill(b, 76u, 0x5Au); fill(one, 8u, 0x81u); fill(o, 40u, 0x19u);
    pre_reset(&s);
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, 1000u, 0) && s.n_stray >= 6u && s.n_pre == 0u,
       "no preamble heard: the header-less rows are strays (%u)", s.n_stray);
    pre_reset(&s); pre_air(G, P, 24u, 1, 1000u, 0u);
    CK(g_ctlb_pre.e[0].src == P && g_ctlb_pre.e[0].tf_hi == CTLB_PREAMBLES + CTLB_V2_BLOCKS(3u)
       && g_ctlb_pre.e[0].tf_lo == 1u + CTLB_V2_BLOCKS(3u) && g_ctlb_pre.e[1].src == 0u,
       "one over's five preambles are one record (to follow %u..%u, second %06x)", g_ctlb_pre.e[0].tf_lo,
       g_ctlb_pre.e[0].tf_hi, (unsigned)g_ctlb_pre.e[1].src);
    CK(v2_air(&s, m, 24u, P, 2u, 0u, 0u, 1400u, 0) && v2_got(&s, m, 24u), "★ a broadcast whose header was lost: delivered");
    CK(s.src == P && s.dst == G && s.ns == 2u && s.k == 3u && s.group && s.resp && s.sap == (CTLB_SAP_V2 >> 4)
       && s.how == CTLB_V2_PRE && s.n_pre == 1u,
       "named as its header would have: src %06x dst %06x ns %u k %u group %u resp %u sap %x how %u pre %u",
       (unsigned)s.src, (unsigned)s.dst, s.ns, s.k, s.group, s.resp, s.sap, s.how, s.n_pre);
    pre_reset(&s); pre_air(ME, P, 24u, 0, 2000u, 0u);
    CK(v2_air(&s, m, 24u, P, 4u, 0u, 0u, 2400u, 0) && v2_got(&s, m, 24u) && !s.group && s.resp && s.dst == ME && s.ns == 4u,
       "★ individual: delivered, a Response owed as its header says (group %u resp %u dst %06x)", s.group, s.resp,
       (unsigned)s.dst);
    pre_reset(&s); pre_air(G, P, 24u, 1, 3000u, 0x0Fu);
    CK(v2_air(&s, m, 24u, P, 5u, 0u, 0x07u, 3400u, 0) && v2_got(&s, m, 24u) && s.par == 1u && s.n_pre == 1u,
       "★ one preamble heard, no header, every data row lost: rebuilt from parity (par %u)", s.par);
    pre_air(G, P, 76u, 1, 4000u, 0u);
    CK(v2_air(&s, b, 76u, P, 6u, 0u, 0u, 4500u, 0) && v2_got(&s, b, 76u) && s.k == CTLB_V2_MAXK, "the longest message (k %u)", s.k);
    pre_air(G, P, 8u, 1, 6000u, 0u);
    CK(v2_air(&s, one, 8u, P, 7u, 0u, 0u, 6300u, 0) && v2_got(&s, one, 8u) && s.k == 1u, "the shortest message (k %u)", s.k);
    pre_reset(&s); pre_air(G, P, 24u, 1, 8000u, 0u);
    CK(!v2_air(&s, o, 40u, P, 1u, 0u, 0u, 8400u, 0) && s.n_pre == 0u, "a length the preambles did not announce: not placed");
    CK(!v2_air(&s, m, 24u, P ^ 1u, 2u, 0u, 0u, 8500u, 0) && s.n_pre == 0u, "another sender's rows: never placed");
    pre_reset(&s); pre_air(G, P, 24u, 1, 9000u, 0u);
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, 9240u + CTLB_PRE_SPAN_MS + 1u, 0) && s.n_pre == 0u,
       "rows long after an over's last preamble: not named by it");
    /* the pump runs behind: a later over's preambles are already noted when an earlier over's row is placed */
    pre_reset(&s); pre_air(G, P, 24u, 1, 10000u, 0u); pre_air(G, Q, 24u, 1, 12000u, 0u);
    CK(v2_air(&s, m, 24u, P, 2u, 0u, 0u, 10500u, 0) && v2_got(&s, m, 24u) && s.src == P,
       "★ a row is named by the over it came in, not the newest (src %06x)", (unsigned)s.src);
    CK(!v2_air(&s, m, 24u, P, 3u, 0u, 0u, 12500u, 0) && s.n_pre == 1u, "a row that came in during another's over: not placed");
    pre_reset(&s);
    {   uint8_t pc[CTLB_CSBK_LEN]; unsigned i;
        for (i = 0; i < CTLB_PREAMBLES; i++) {
            ctlb_preamble_build(pc, G, P, (uint8_t)((CTLB_PREAMBLES - i) + CTLB_V2_BLOCKS(3u)), 1);
            pc[2] = (uint8_t)(pc[2] & 0x7Fu);                 /* CSBK content follows, not data */
            ctlb_pre_note(pc, CTLB_CSBK_LEN, 13000u + 60u * i); } }
    CK(!v2_air(&s, m, 24u, P, 2u, 0u, 0u, 13400u, 0) && s.n_pre == 0u, "a preamble for CSBK content names no data message");
    pre_reset(&s); pre_air(G, P, 24u, 1, 14000u, 0u);
    CK(v2_air(&s, m, 24u, P, 2u, 0u, 0u, 14400u, 1) && v2_got(&s, m, 24u) && s.how == CTLB_V2_BY_HDR && s.n_pre == 0u,
       "the header heard: it opens the message, the preambles are not needed (how %u pre %u)", s.how, s.n_pre);
    pre_reset(&s);
}

int main(void)
{
    t_constants(); t_header(); t_segment(); t_burst(); t_roundtrip(); t_classify(); t_response(); t_bulk_hdr(); t_bulk_route(); t_bulk_par();
    t_v2_header(); t_v2_rows(); t_v2_roundtrip(); t_v2_fresh(); t_v2_identity(); t_v2_stale(); t_v2_again();
    t_v2_shelf(); t_v2_shelf_rows(); t_v2_expect(); t_v2_pair(); t_v2_rank();
    t_v2_peer(); t_v2_again_nohdr(); t_v2_preamble();
    if (fails) { printf("ctlbursthost: %d FAILED\n", fails); return 1; }
    printf("ctlbursthost: all checks passed (hdr %u B, block %u B, max %u B / %u blocks)\n",
           CTLB_HDR_LEN, CTLB_BLK_LEN, CTLB_MAX_MSG, CTLB_MAX_BLOCKS);
    return 0;
}

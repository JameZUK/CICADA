/* ctl_burst.inc.c — carries AESFH control messages over DMR packet data bursts: the burst formats (preamble CSBK, data
 * header, confirmed rate-1/2 blocks, Response), RX classification and reassembly. Formats and state only; main.c
 * includes this unit, then ctl_burst_rx.inc.c (the receive pump) and ctl_burst_tx.inc.c (the keyer).
 *
 * ── Purpose
 * control.h builds the authenticated message types; this is what carries one to the other radio. Pairing, time sync
 * and calls all ride on it.
 *
 * ── Why data bursts and not the voice path
 * Riding the voice slots would have reused a proven path for free, but a DMR data burst is the
 * standards-correct carrier and the SCT already implements it: the FEC, interleaving and CRC are the
 * baseband's job exactly as they are for voice. The firmware only supplies the header and the payload blocks.
 *
 * ── Every format here is the stock D878 firmware's (gated by check_data_burst.py against the stock image)
 *   data header   FrameProperty 0x06, DataLength 10
 *   rate-1/2 data FrameProperty 0x07, DataLength 12
 * and the burst wrapper `{0x43, FrameProperty, DataLength, body...}` is the shape voice.inc.c
 * already builds for its LC header — one convention, not a second one.
 *
 * ── Length is the control layer's job
 * The header carries blocks-to-follow, so reassembly knows how many blocks to wait for but not how
 * many bytes of the last block are real. It delivers `blocks * CTLB_CONF_PAY` and lets the control layer read
 * its own LEN field (control.h byte 8). That is deliberate: a second length field here would be a second source
 * of truth about the same thing, and the padding is zero anyway. */
#define MON_UNIT_CTLBURST 1

#define CTLB_FIELD       0x43u   /* DIGC_DATA_FRAME — the one burst field */
#define CTLB_FP_HEADER   0x06u   /* proven against the stock image (check_data_burst.py) */
#define CTLB_FP_RATE12   0x07u   /* the stock rate table's rate-1/2 entry */
#define CTLB_HDR_LEN     10u
#define CTLB_BLK_LEN     12u     /* rate-1/2 unconfirmed — the ETSI block size */
#define CTLB_MAX_BLOCKS   8u     /* 96 B on the air */
/* Confirmed data. DMR confirmed rate-1/2: per-block DBSN + CRC-9 (SCT) + a full-message CRC-32 (SCT), with ARQ
 * retransmit, byte-exact with the stock firmware's block, header, length and Response builders. A confirmed block
 * carries 10 payload octets (12 - DBSN - CRC-9), and stock reserves a 4-octet full-message CRC-32 the SCT fills. The
 * SCT checks each block's CRC-9 and flags a failed block rather than dropping it (ctlb_rx_block); the CMAC judges the
 * whole message. */
#define CTLB_CONF_PAY    10u     /* confirmed rate-1/2 payload/block = 12 - (DBSN + CRC-9) */
#define CTLB_CRC_LEN      4u     /* SCT-appended full-message CRC-32 (as stock: total = user_len + 4) */
#define CTLB_MAX_MSG     (CTLB_MAX_BLOCKS * CTLB_CONF_PAY - CTLB_CRC_LEN)   /* 76 B: 8 confirmed blocks incl the CRC */
#define CTLB_RX_BUF      (CTLB_MAX_BLOCKS * CTLB_CONF_PAY)   /* 80 B: reassembled payload incl the CRC-32 region */

#define CTLB_DPF_SHORT_DEFINED 0x0Du  /* defined-short-data DPF (not used — see UNCONFIRMED below) */
/* The stock firmware's SMS data header, captured: the working multi-block data call airs a header value
 * `82 46 <dst3> <src3> 84 00` — DPF 0x2 (unconfirmed data), not 0x0D, and blocks-to-follow encoded as 0x80|count
 * (byte8=0x84 for 4 blocks), not (count<<2). A data-aware SCT frames the block phase from the header it is fed: with
 * DPF 0x0D and (count<<2) it aired ~1 block. */
#define CTLB_DPF_UNCONFIRMED   0x02u  /* PROVEN on the wire: stock SMS header byte0 low nibble */
#define CTLB_DPF_CONFIRMED     0x03u  /* confirmed data — byte0 low nibble (stock's header builder) */
#define CTLB_HDR_A             0x40u  /* header byte0 bit6 = A (response requested); set for confirmed */
#define CTLB_HDR_SAP           0x40u  /* SAP nibble (high) of header byte1; low nibble = Pad Octet Count */
#define CTLB_HDR_FSN_LAST      0x08u  /* header byte9 low nibble for DPF 3 (as stock sets it) */
#define CTLB_SAP_UDT           0x00u

/* ── The preamble — stock's data call does not start with the header ─────────────────────────────
 * Measured first: a control train sent as header + blocks straight after key-up left the receiver's demodulator
 * with nothing — not one event, over 748 ms of hot PA. The stock firmware's packet-data start queues, in this order,
 *     5 x PREAMBLE CSBK  ->  data header (kind 3)  ->  N x data block (kind 4)
 * and hands the SCT one burst per ready-for-next. The preamble is what gives a receiver hunting for
 * sync a contiguous, addressed, decodable run before the byte that matters arrives — ETSI TS 102
 * 361-2's Preamble CSBK PDU exists for exactly this, and this firmware's RX takes ~0.5 s to its first frame sync
 * (mode_dmr.inc.c). Without it the header is on the air before the receiver is.
 *
 * Count: 5 is stock's own figure for its data call; every other call kind uses the codeplug byte, which stock
 * floors at 5. So 5 is the minimum stock will ever air and the exact value on the data path. Not a guess.
 *
 * Bytes, from stock's CSBK builder (the preamble case), FrameProperty 0x03 (CSBK), DataLength 10:
 *   [0] 0xBD  = LB(0x80) | PF(0) | CSBKO 0x3D (preamble)     `(opcode & 0x3f) + 0x80 & 0xbf`
 *   [1] FID   = the configured feature-set id, 0 standard
 *   [2] bit7  DATA FOLLOWS (1: data content, 0: CSBK)         set for call kinds 4..7 — the data calls
 *       bit6  GROUP (1) / INDIVIDUAL (0)                      stock sets it exactly when it sets header bit7 (ETSI
 *                                                             G/I: 1 = group); dsd-fme labels a group preamble with
 *                                                             it clear "Individual Data", and stock's own group SMS
 *                                                             airs preamble `c0` with header `82`.
 *       Invariant (stock): preamble bit6 == header bit7. ctlbursttxhost pins it.
 *   [3] bursts still to follow, decremented per preamble
 *   [4..6] target id, [7..9] source id                         the same pair the header uses
 * The count seeds at blocks+6 and is pre-decremented, so the first preamble says blocks+5 and the
 * fifth says blocks+1 = "the header and the blocks are still coming". */
#define CTLB_FP_CSBK        0x03u   /* proven against the stock image — the same nibble the RX switch reads */
#define CTLB_CSBK_LEN       10u
#define CTLB_CSBKO_PREAMBLE 0x3Du   /* ETSI CSBKO for Preamble; stock uses 0x3d */
#define CTLB_PREAMBLES      5u      /* stock's data-call count (check_data_burst.py reads it from the image) */
#define CTLB_FID_STANDARD   0x00u
/* The key bracket's bound on an open RX transaction (ctl_burst_tx.inc.c ctlb_key_begin says why it holds and why
 * 2000 ms). Here, with the transport's shared constants, because the pairing sizes its REPLY re-air gap from it
 * (pair_wire.inc.c PAIR_RB_GAP_MS) and the pairing's host test builds without the emission layer. */
#define CTLB_RXHOLD_MAX_MS  2000u

/* The preamble CSBK, byte-for-byte as stock's CSBK builder lays it out. `to_follow` is the number
 * of bursts the receiver should still expect after this one. */
static void ctlb_preamble_build(uint8_t p[CTLB_CSBK_LEN], uint32_t dst, uint32_t src,
                                uint8_t to_follow, int group)
{
    p[0] = (uint8_t)(0x80u | CTLB_CSBKO_PREAMBLE);               /* LB=1 PF=0 CSBKO=0x3D -> 0xBD */
    p[1] = CTLB_FID_STANDARD;
    p[2] = (uint8_t)(0x80u | (group ? 0x40u : 0x00u));           /* data follows | G/I: 1 = GROUP (as stock) */
    p[3] = to_follow;
    p[4] = (uint8_t)(dst >> 16); p[5] = (uint8_t)(dst >> 8); p[6] = (uint8_t)dst;
    p[7] = (uint8_t)(src >> 16); p[8] = (uint8_t)(src >> 8); p[9] = (uint8_t)src;
}

/* Returns 1 for a preamble CSBK this radio would have built (the RX side counts these; it never acts on
 * one — the header is what starts a message). The opcode test is stock's `burst[2] & 0x3f == 0x3d`. */
__attribute__((unused))  /* host-tested API (ctlbursttxhost.c), unused in the image (RX counts preambles, never acts) but the unit test exercises it. Not dead. */ static int ctlb_preamble_parse(const uint8_t p[CTLB_CSBK_LEN], uint32_t *dst, uint32_t *src,
                               uint8_t *to_follow, uint8_t *group)
{
    if ((p[0] & 0x3Fu) != CTLB_CSBKO_PREAMBLE) return 0;
    *group     = (uint8_t)((p[2] & 0x40u) ? 1u : 0u);         /* bit6 = GROUP (as stock) */
    *to_follow = p[3];
    *dst       = ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 8) | p[6];
    *src       = ((uint32_t)p[7] << 16) | ((uint32_t)p[8] << 8) | p[9];
    return 1;
}

/* ── the 10-byte data header, laid out as the D878 builds it ─────────────────────────────────── */
static void ctlb_hdr_build(uint8_t h[CTLB_HDR_LEN], uint32_t dst, uint32_t src,
                           uint8_t blocks, int group)
{
    unsigned i;
    for (i = 0; i < CTLB_HDR_LEN; i++) h[i] = 0;
    h[0] = (uint8_t)((group ? 0x80u : 0x00u) | CTLB_HDR_A | CTLB_DPF_CONFIRMED); /* G/I | A(confirmed) | DPF 0x03 */
    h[1] = CTLB_HDR_SAP;   /* SAP(hi); low nibble = Pad Octet Count, set by the sender from the msg length */
    h[2] = (uint8_t)(dst >> 16); h[3] = (uint8_t)(dst >> 8); h[4] = (uint8_t)dst;
    h[5] = (uint8_t)(src >> 16); h[6] = (uint8_t)(src >> 8); h[7] = (uint8_t)src;
    h[8] = (uint8_t)(0x80u | (blocks & 0x7Fu));      /* full-message | blocks-to-follow */
    h[9] = CTLB_HDR_FSN_LAST;                        /* as stock: DPF 3 -> byte9 low nibble 8 */
}
/* N(S): byte9 = N(S)<<4 | FSN, as stock. The sender steps N(S) 0..7 per new message and a resend keeps its message's
 * N(S); the receiver echoes it in its Response (byte9 & 7). */
static void ctlb_hdr_set_ns(uint8_t h[CTLB_HDR_LEN], uint8_t ns)
{ h[9] = (uint8_t)(((ns & 7u) << 4) | (h[9] & 0x0Fu)); }

/* ── The Response PDU — stock's confirmed-data ARQ answer ─────────────────────────────────────────
 * Byte-exact with the stock firmware's Response builder. A 10-byte header, FrameProperty 6 like a data header, told
 * apart by DPF = 1 in byte 0:
 *   [0] 0x01            G/I=0 A=0 DPF=1 (Response)
 *   [1] SAP << 4        the SAP of the message being answered
 *   [2..4] dst          the answered message's source
 *   [5..7] src          this radio's own id
 *   [8] 0x00            blocks-to-follow (stock never airs its SACK bitmap block)
 *   [9] Class<<6 | Type<<3 | N(S)&7
 * Stock's (Class,Type) from the reception status: 0/1 -> (0,1) ACK · 2 -> (1,1) NACK · 8 -> (2,0) SACK. */
#define CTLB_DPF_RESPONSE   0x01u
#define CTLB_RESP_ACK_CLS   0u      /* stock status 0/1 -> Class 0 Type 1 = ACK */
#define CTLB_RESP_ACK_TYP   1u
#define CTLB_RESP_NACK_CLS  1u      /* stock status 2   -> Class 1 Type 1 = NACK */
#define CTLB_RESP_NACK_TYP  1u
/* one Response, owed or arrived (ctl_burst_rx.inc.c) and aired (ctl_burst_tx.inc.c) */
typedef struct { uint8_t pend; uint32_t dst, src; uint8_t cls, typ, ns; } ctlb_resp_evt;   /* ns = the answered message's N(S) */

static void ctlb_resp_build(uint8_t h[CTLB_HDR_LEN], uint32_t dst, uint32_t src,
                            uint8_t sap, uint8_t cls, uint8_t typ, uint8_t ns)
{
    unsigned i;
    for (i = 0; i < CTLB_HDR_LEN; i++) h[i] = 0;
    h[0] = CTLB_DPF_RESPONSE;                               /* individual, A=0, DPF 1 */
    h[1] = (uint8_t)((sap & 0x0Fu) << 4);
    h[2] = (uint8_t)(dst >> 16); h[3] = (uint8_t)(dst >> 8); h[4] = (uint8_t)dst;
    h[5] = (uint8_t)(src >> 16); h[6] = (uint8_t)(src >> 8); h[7] = (uint8_t)src;
    h[8] = 0u;
    h[9] = (uint8_t)(((cls & 3u) << 6) | ((typ & 7u) << 3) | (ns & 7u));
}

/* Returns 1 for a Response header (DPF 1); fills addressing and the class/type. The inverse of
 * ctlb_resp_build and of stock's Response read (class = byte9 >> 6). */
static int ctlb_resp_parse(const uint8_t h[CTLB_HDR_LEN], uint32_t *dst, uint32_t *src,
                           uint8_t *cls, uint8_t *typ)
{
    if ((h[0] & 0x0Fu) != CTLB_DPF_RESPONSE) return 0;
    *dst = ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 8) | h[4];
    *src = ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
    *cls = (uint8_t)(h[9] >> 6);
    *typ = (uint8_t)((h[9] >> 3) & 7u);
    return 1;   /* N(S) = h[9] & 7 — read by the caller that needs it (ctlb_rx_pump) */
}

/* Returns 1 on a header this unit understands. Rejects a foreign DPF rather than guessing at its layout. */
static int ctlb_hdr_parse(const uint8_t h[CTLB_HDR_LEN], uint32_t *dst, uint32_t *src,
                          uint8_t *blocks, uint8_t *group)
{
    if ((h[0] & 0x0Fu) != CTLB_DPF_CONFIRMED) return 0;   /* DPF 0x03 confirmed data */
    *group  = (uint8_t)((h[0] & 0x80u) ? 1u : 0u);
    *dst    = ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 8) | h[4];
    *src    = ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
    *blocks = (uint8_t)(h[8] & 0x7Fu);              /* blocks-to-follow, bits 0-6 (bit7 = full-message) */
    return (*blocks >= 1u && *blocks <= CTLB_MAX_BLOCKS);
}

/* Confirmed data: 10 payload octets/block + the SCT's 4-octet full-message CRC-32 (as stock). */
static unsigned ctlb_blocks_for(unsigned len)
{ return (len + CTLB_CRC_LEN + CTLB_CONF_PAY - 1u) / CTLB_CONF_PAY; }

/* DMR Pad Octet Count = blocks*payload - (len + CRC), the header byte1 low nibble (as stock). */
static unsigned ctlb_pad_octets(unsigned len)
{ return ctlb_blocks_for(len) * CTLB_CONF_PAY - (len + CTLB_CRC_LEN); }

/* One 12-byte confirmed data block body (stock's block builder, confirmed branch):
 *   out[0] = DBSN (Data Block Serial Number = block index) in bits 7-1; bit0 = CRC-9 hi bit
 *   out[1] = CRC-9 low byte
 *   out[2..11] = 10 payload octets, msg[idx*10 ..], zero-padded past the message
 * The MCU sets the DBSN and zeroes the CRC-9 slot (out[0] bit0 + out[1]); the SCT computes the per-
 * block CRC-9 and the trailing full-message CRC-32 (which lands in the zero-padded tail). */
static void ctlb_block_fill(uint8_t out[CTLB_BLK_LEN], const uint8_t *msg, unsigned len, unsigned idx)
{
    unsigned i, base = idx * CTLB_CONF_PAY;
    out[0] = (uint8_t)((idx & 0x7Fu) << 1);   /* DBSN<<1; bit0 left 0 for the SCT's CRC-9 */
    out[1] = 0u;                              /* CRC-9 low byte — SCT-filled */
    for (i = 0; i < CTLB_CONF_PAY; i++)
        out[2 + i] = (base + i < len) ? msg[base + i] : 0u;
}

/* Wrap a header or block into the burst the SCT path already sends. Returns its length. */
static unsigned ctlb_burst(uint8_t *out, uint8_t fp, const uint8_t *body, uint8_t len)
{
    unsigned i;
    out[0] = CTLB_FIELD; out[1] = fp; out[2] = len;
    for (i = 0; i < len; i++) out[3 + i] = body[i];
    return 3u + len;
}

/* ── BULK (#129): one long blob in the same over, after the message ──────────────────────────────────────────────
 * The hybrid pairing sends an ML-KEM-1024 encapsulation key (1,568 B) one way and a ciphertext (1,568 B) the other,
 * each with a 16-byte integrity trailer: twenty times a pairing frame, and far past one data message (CTLB_MAX_MSG).
 * They air in the SAME keyed over as the pairing frame, right after its blocks, as SEGMENTS. Each segment is an
 * ordinary confirmed data message — header, unit blocks, and the block the SCT's CRC-32 lands in — whose header differs
 * from control's in three fields: SAP 9 (ETSI "proprietary packet data") instead of 4, A = 0 (no Response is owed: a
 * lost block is recovered by the pairing's own repeat airings), and N(S) = the segment's index.
 *
 * EVERY BLOCK CHECKS ITSELF. Its 10 payload bytes are one UNIT — 8 bytes of the blob — and a CRC-16 over (session,
 * segment, index, those 8 bytes); the session, segment and index are not aired, both ends know them. Measured on the
 * bench 2026-12-04 (#129 S2a, 25b04fd7; 24 airings, both directions, two power levels): the SCT gives no per-block
 * verdict (its bit 6 marked correct and wrong blocks alike, and it delivers every CRC-9 as zero), ~1 % of received blocks
 * were wrong, and a router that trusted a block's DBSN or its segment's header lost up to 193 blocks to one bad DBSN.
 * So the receiver places a block wherever its CRC checks — a lost header or a wrong DBSN costs that block, never its
 * segment — and a wrong block is never kept. Unit u (blob bytes u*8 .. u*8+7, zero past the end) airs as segment
 * u / CTLB_BULK_UNITS_SEG, DBSN u % CTLB_BULK_UNITS_SEG. */
#define CTLB_SAP_BULK       0x90u                                         /* SAP 9, byte1's high nibble */
#define CTLB_BULK_UNIT      8u                                            /* blob bytes per block */
#define CTLB_BULK_UNITS_SEG 63u                                           /* unit blocks per segment; + the CRC-32 one */
#define CTLB_BULK_MAX       1600u                                         /* ek or ct (1,568) + its trailer (16) */
#define CTLB_BULK_NUNITS(len) (((len) + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT)
#define CTLB_BULK_NSEG(len)  ((CTLB_BULK_NUNITS(len) + CTLB_BULK_UNITS_SEG - 1u) / CTLB_BULK_UNITS_SEG)
_Static_assert(CTLB_BULK_UNIT + 2u == CTLB_CONF_PAY, "a unit and its CRC-16 fill a confirmed block's payload");
_Static_assert(CTLB_BULK_NSEG(CTLB_BULK_MAX) <= 8u, "a segment's index travels in the 3-bit N(S)");
_Static_assert(CTLB_BULK_UNITS_SEG + 1u <= 128u, "a block's index in its segment travels in the 7-bit DBSN");
typedef struct ctlb_bulk_tail { const uint8_t *data; unsigned len; uint8_t sess; } ctlb_bulk_tail;   /* a blob aired after the message */

/* CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over session, segment, index and the unit: an RF check, not a MAC — the
 * pairing's transcript hash and key confirmation are what an attacker meets. */
static uint16_t ctlb_bulk_crc(uint8_t sess, unsigned seg, unsigned idx, const uint8_t *unit)
{
    uint8_t pre[3]; uint16_t c = 0xFFFFu; unsigned i, b;
    pre[0] = sess; pre[1] = (uint8_t)seg; pre[2] = (uint8_t)idx;
    for (i = 0; i < 3u + CTLB_BULK_UNIT; i++) {
#ifndef CTLB_FAULT_BULK_CRC_NO_SEG      /* R-C3: the CRC ignores the segment (a header-less block lands anywhere) */
        uint8_t x = i < 3u ? pre[i] : unit[i - 3u];
#else
        uint8_t x = i < 3u ? (i == 1u ? 0u : pre[i]) : unit[i - 3u];
#endif
        c = (uint16_t)(c ^ ((uint16_t)x << 8));
        for (b = 0; b < 8u; b++) c = (uint16_t)((c & 0x8000u) ? (((unsigned)c << 1) ^ 0x1021u) : ((unsigned)c << 1));
    }
    return c;
}
/* the unit blocks in segment s of a len-byte blob (0 past the last) */
static unsigned ctlb_bulk_seg_units(unsigned len, unsigned s)
{
    unsigned n = CTLB_BULK_NUNITS(len), off = s * CTLB_BULK_UNITS_SEG;
    if (off >= n) return 0u;
    return (n - off > CTLB_BULK_UNITS_SEG) ? CTLB_BULK_UNITS_SEG : n - off;
}
/* segment s as a DMR message: its unit blocks' payload bytes (the SCT's CRC-32 then takes one more block) */
static unsigned ctlb_bulk_seg_len(unsigned len, unsigned s) { return ctlb_bulk_seg_units(len, s) * CTLB_CONF_PAY; }
/* the bursts a bulk tail adds to the over: one header and its blocks per segment */
static unsigned ctlb_bulk_bursts(const ctlb_bulk_tail *bt)
{
    unsigned s, n = 0u;
    if (!bt) return 0u;
    for (s = 0; s < CTLB_BULK_NSEG(bt->len); s++) n += 1u + ctlb_blocks_for(ctlb_bulk_seg_len(bt->len, s));
    return n;
}
/* a bulk segment's header: control's header with SAP 9, A = 0, N(S) = the segment index, and its own pad count */
static void ctlb_bulk_hdr_build(uint8_t h[CTLB_HDR_LEN], uint32_t dst, uint32_t src, unsigned seglen, unsigned seg,
                                int group)
{
    ctlb_hdr_build(h, dst, src, (uint8_t)ctlb_blocks_for(seglen), group);
    h[0] = (uint8_t)(h[0] & (uint8_t)~CTLB_HDR_A);
    h[1] = (uint8_t)(CTLB_SAP_BULK | (ctlb_pad_octets(seglen) & 0x0Fu));
    ctlb_hdr_set_ns(h, (uint8_t)seg);
}
/* block i of segment s: unit s*63+i with its CRC-16, or — past the units — the block the SCT's CRC-32 fills (zeros) */
static void ctlb_bulk_block_fill(uint8_t out[CTLB_BLK_LEN], const ctlb_bulk_tail *bt, unsigned s, unsigned i)
{
    unsigned j, u = s * CTLB_BULK_UNITS_SEG + i;
    uint16_t c;
    out[0] = (uint8_t)((i & 0x7Fu) << 1);     /* DBSN<<1; bit0 left 0 for the SCT's CRC-9 */
    out[1] = 0u;
    for (j = 2; j < CTLB_BLK_LEN; j++) out[j] = 0u;
    if (i >= ctlb_bulk_seg_units(bt->len, s)) return;
    for (j = 0; j < CTLB_BULK_UNIT; j++) {
        unsigned at = u * CTLB_BULK_UNIT + j;
        out[2 + j] = at < bt->len ? bt->data[at] : 0u;
    }
    c = ctlb_bulk_crc(bt->sess, s, i, out + 2);
    out[2 + CTLB_BULK_UNIT] = (uint8_t)(c >> 8); out[3 + CTLB_BULK_UNIT] = (uint8_t)c;
}

/* ── RX classification: exactly the switch stock runs ────────────────────────────────────────────
 * Stock's LC-burst decoder dispatches on `burst[0] & 0x0f` — the same nibble the TX builders write. This mirrors the
 * arms the firmware cares about; everything else is not ours and must be left alone rather than guessed at, because
 * voice and LC bursts share this ring. */
#define CTLB_T_PI        0x00u
#define CTLB_T_VOICE_LC  0x01u
#define CTLB_T_TERM      0x02u
#define CTLB_T_CSBK      CTLB_FP_CSBK   /* one number, declared once — see CTLB_T_HEADER below */
/* The same fact, declared once. The TX FrameProperty and the RX type nibble are one value — stock writes it in the
 * builders and switches on it in its decoder. Declaring both would be a second source of truth about one number (a
 * fault injection that changed CTLB_T_HEADER alone moved the test with the code and went undetected). Aliasing them
 * means check_data_burst.py's image diff covers the RX side too. */
#define CTLB_T_HEADER    CTLB_FP_HEADER
#define CTLB_T_RATE12    CTLB_FP_RATE12
#define CTLB_T_RATE34    0x08u    /* rate 3/4 — from stock's rate table, unused here */
#define CTLB_T_RATE1     0x0Au    /* rate 1   — likewise */

typedef enum {
    CTLB_C_OTHER = 0,   /* voice, LC, terminator, CSBK — not ours, do not touch */
    CTLB_C_HEADER,      /* a data header: starts a message */
    CTLB_C_BLOCK        /* a data block: payload */
} ctlb_class;

/* Classify a received burst. `len_out` gets the block payload length for a BLOCK (12/18/24), which
 * is stock's own rate table — the TX and RX sides agree on these three values. */
static ctlb_class ctlb_classify(uint8_t frame_property, uint8_t *len_out)
{
    uint8_t t = (uint8_t)(frame_property & 0x0Fu);
    if (frame_property & 0x30u) return CTLB_C_OTHER;   /* voice class: never ours */
    switch (t) {
    case CTLB_T_HEADER: if (len_out) *len_out = CTLB_HDR_LEN; return CTLB_C_HEADER;
    case CTLB_T_RATE12: if (len_out) *len_out = 12u;          return CTLB_C_BLOCK;
    case CTLB_T_RATE34: if (len_out) *len_out = 18u;          return CTLB_C_BLOCK;
    case CTLB_T_RATE1:  if (len_out) *len_out = 24u;          return CTLB_C_BLOCK;
    default:                                                  return CTLB_C_OTHER;
    }
}

/* FrameProperty bit 6 on receive = the SCT's "failed validation" mark (as stock reads it). */
#define CTLB_FP_FAILED 0x40u

/* ── BULK RX: the units parked as they arrive ───────────────────────────────────────────────────────────────────
 * Runs on the RX service thread for every control-class burst, before the stash (ctlb_rx_route77). It reads a header's
 * SAP and N(S), and checks a block's CRC-16 against at most CTLB_BULK_SEGS candidate segments, then copies 8 bytes:
 * never blocks, never decodes a message. A bulk header (SAP 9) starts a bulk train and names the segment to try first;
 * the train ends at the next control header or a non-data burst (a preamble, the terminator, voice). Bulk blocks NEVER
 * reach the stash: 200 blocks would overrun its six slots and flood control's reassembly with strays. Armed (a park in the
 * arena), a block is placed where its CRC checks — the named segment first, then the others — so a block whose header
 * was lost still lands, and a block that checks nowhere (damaged, or the SCT's CRC-32 block) is counted and dropped. An
 * armed receiver also tries a block that arrives OUTSIDE a train (its segment's header lost before any other): a match
 * is ours; a control block matches a candidate with probability ~4 in 65,536 and would cost one ARQ resend. Unarmed, a
 * block inside a train is swallowed and one outside goes to the stash as before. The SCT's bit 6 is only counted
 * (`flag`): it is no verdict (measured on the bench, 2026-12-04). */
#define CTLB_BULK_UNITS_MAX CTLB_BULK_NUNITS(CTLB_BULK_MAX)            /* 200 */
#define CTLB_BULK_SEGS      CTLB_BULK_NSEG(CTLB_BULK_MAX)              /* 4 */
#define CTLB_BULK_MAP       ((CTLB_BULK_UNITS_MAX + 7u) / 8u)
#define CTLB_BULK_CUR_NONE  0xFFu      /* not in a bulk train */
#define CTLB_BULK_CUR_ANY   0xFEu      /* in a bulk train whose segment is unknown (its header was flagged or odd) */
typedef struct {
    uint8_t  unit[CTLB_BULK_UNITS_MAX][CTLB_BULK_UNIT];  /* the blob, in order: unit u at [u] */
    uint8_t  seen[CTLB_BULK_MAP];                        /* unit parked */
    uint16_t len;                                        /* the blob's length in bytes: what this park expects */
    uint8_t  sess;                                       /* the session byte its CRCs are computed with */
} ctlb_bulk_park;
typedef struct {
    ctlb_bulk_park *volatile park;     /* armed when non-0: in the arena (rf.inc.c) */
    volatile uint8_t inflight;         /* 1 while a route may still write through a `park` it loaded (ctlb_bulk_disarm) */
    uint8_t  cur;                      /* the segment the last bulk header named, or CTLB_BULK_CUR_* */
    uint16_t hdr, hdr_flag, hdr_bad, blk, flag, dup, conflict, crcbad, tail, moved, lone;
    uint32_t tk_first, tk_last;        /* the first and the last unit parked */
    uint16_t miss_n;                   /* the last park disarmed: how many units it still lacked (#139) ... */
    uint8_t  miss[8];                  /* ... and the first of them, by index — read after a pairing gives up */
} ctlb_bulk_rx;
static int ctlb_bulk_seen(const ctlb_bulk_park *p, unsigned u) { return (p->seen[u >> 3] >> (u & 7u)) & 1u; }

/* the segment a block's CRC places it in, trying `first` before the others; -1 when it checks nowhere */
static int ctlb_bulk_place(const ctlb_bulk_park *p, unsigned first, unsigned dbsn, const uint8_t *pay)
{
    unsigned k, seg, nseg = CTLB_BULK_NSEG(p->len);
    const uint16_t got = (uint16_t)(((uint16_t)pay[CTLB_BULK_UNIT] << 8) | pay[CTLB_BULK_UNIT + 1u]);
    for (k = 0; k <= nseg; k++) {
        if (k == 0u) { if (first >= nseg) continue; seg = first; }
        else { seg = k - 1u; if (seg == first) continue; }
        if (dbsn >= ctlb_bulk_seg_units(p->len, seg)) continue;
#ifndef CTLB_FAULT_BULK_NO_CRC          /* R-C3: a damaged block parked -> ctlbursthost FAILS */
        if (ctlb_bulk_crc(p->sess, seg, dbsn, pay) != got) continue;
#endif
        return (int)seg;
    }
    return -1;
}

#ifndef CTLB_BULK_ROUTE_PROBE
#define CTLB_BULK_ROUTE_PROBE(b) ((void)0)   /* a host test's look inside a route (ctlbursthost: inflight is set here) */
#endif
static int ctlb_bulk_route_(ctlb_bulk_rx *b, uint8_t fp, const uint8_t *body, unsigned len, uint32_t tk)
{
    uint8_t blen = 0;
    ctlb_class c = ctlb_classify(fp, &blen);
    ctlb_bulk_park *p = b->park;
    CTLB_BULK_ROUTE_PROBE(b);
    if (c == CTLB_C_OTHER) { b->cur = CTLB_BULK_CUR_NONE; return 0; }   /* a preamble, terminator, voice: a train ends */
    if (c == CTLB_C_HEADER) {
        unsigned seg, nb;
        if (len < CTLB_HDR_LEN || (body[0] & 0x0Fu) != CTLB_DPF_CONFIRMED || (body[1] & 0xF0u) != CTLB_SAP_BULK) {
            b->cur = CTLB_BULK_CUR_NONE; return 0; }                     /* control's header, or a Response */
        b->hdr++;
        b->cur = CTLB_BULK_CUR_ANY;
        if (fp & CTLB_FP_FAILED) { b->hdr_flag++; return 1; }           /* still a bulk train; its N(S) is not trusted */
        seg = (body[9] >> 4) & 7u; nb = body[8] & 0x7Fu;
        if (seg >= CTLB_BULK_SEGS || nb == 0u || nb > CTLB_BULK_UNITS_SEG + 1u) { b->hdr_bad++; return 1; }
        b->cur = (uint8_t)seg;
        return 1;
    }
    {
        const int train = b->cur != CTLB_BULK_CUR_NONE;
        unsigned dbsn, u, i, diff = 0u;
        int seg;
        if (blen != CTLB_BLK_LEN || len < CTLB_BLK_LEN) return train;      /* not a rate-1/2 block: never ours to place */
        if (!p) return train;                                              /* unarmed: swallow a train's, pass the rest */
        if (fp & CTLB_FP_FAILED) b->flag++;
        dbsn = (body[0] >> 1) & 0x7Fu;
#ifdef CTLB_FAULT_BULK_NO_LONE           /* R-C3: a block whose segment's header was lost is not tried -> ctlbursthost FAILS */
        if (!train) return 0;
#endif
        seg = ctlb_bulk_place(p, train ? b->cur : CTLB_BULK_CUR_NONE, dbsn, body + 2);
        if (seg < 0) {
            if (!train) return 0;                                          /* not ours: a control block, to the stash */
            if (b->cur < CTLB_BULK_SEGS && dbsn == ctlb_bulk_seg_units(p->len, b->cur)) b->tail++;  /* the CRC-32 block */
            else b->crcbad++;
            return 1;
        }
        if (!train) b->lone++;                                             /* placed with its segment's header lost */
        else if ((unsigned)seg != b->cur) b->moved++;                      /* placed in another segment than named */
        u = (unsigned)seg * CTLB_BULK_UNITS_SEG + dbsn;
        if (ctlb_bulk_seen(p, u)) {
            for (i = 0; i < CTLB_BULK_UNIT; i++) diff |= (unsigned)(p->unit[u][i] ^ body[2 + i]);
            if (diff) b->conflict++;                                       /* two copies that both check: a CRC collision */
            b->dup++;
            return 1;
        }
        for (i = 0; i < CTLB_BULK_UNIT; i++) p->unit[u][i] = body[2 + i];
        p->seen[u >> 3] = (uint8_t)(p->seen[u >> 3] | (1u << (u & 7u)));
        b->blk++;
        if (!b->tk_first) b->tk_first = tk ? tk : 1u;
        b->tk_last = tk;
        return 1;
    }
}
/* Returns 1 when the burst was bulk (consumed here), 0 when it is control's (or not ours) and goes on to the stash.
 * `inflight` brackets the load of `park` and every write through it: the threads are round-robin, so the console can run
 * between the two, and a caller that disarms to wipe or re-use the park waits until no route is inside (ctlb_bulk_disarm,
 * ctl_bulk.inc.c). Set before the load, so a route that starts after the disarm loads 0. */
static int ctlb_bulk_route(ctlb_bulk_rx *b, uint8_t fp, const uint8_t *body, unsigned len, uint32_t tk)
{
    int r;
#ifndef CTLB_FAULT_BULK_NO_INFLIGHT      /* R-C3: the route never says it is inside -> ctlbursthost t_bulk_route FAILS */
    b->inflight = 1u;
#endif
    r = ctlb_bulk_route_(b, fp, body, len, tk);
    b->inflight = 0u;
    return r;
}
/* units parked of the park's blob; complete when it equals CTLB_BULK_NUNITS(p->len) */
static unsigned ctlb_bulk_have(const ctlb_bulk_park *p)
{ unsigned u, n = 0u; for (u = 0; u < CTLB_BULK_NUNITS(p->len); u++) n += (unsigned)ctlb_bulk_seen(p, u); return n; }
/* The units the park still lacks: their count, and the first `max` of them by index into out[]. #139: a join stalled
 * one unit short through four airings (197 of 198 parked, 489 duplicates) — a unit lost every airing is systematic, and
 * WHICH unit (a block position, or the bytes it carries) is the next question; the count alone cannot answer it. */
static unsigned ctlb_bulk_missing(const ctlb_bulk_park *p, uint8_t *out, unsigned max)
{
    unsigned u, n = 0u;
    for (u = 0; u < CTLB_BULK_NUNITS(p->len); u++)
#ifndef CTLB_FAULT_MISS_COUNTS_SEEN        /* R-C3: the list names the units it HAS -> ctlbursthost t_bulk_route FAILS */
        if (!ctlb_bulk_seen(p, u)) { if (n < max) out[n] = (uint8_t)u; n++; }
#else
        if (ctlb_bulk_seen(p, u)) { if (n < max) out[n] = (uint8_t)u; n++; }
#endif
    return n;
}

/* ── RX reassembly ───────────────────────────────────────────────────────────────────────────── */
typedef struct {
    uint8_t  buf[CTLB_RX_BUF];
    uint8_t  want, got;          /* blocks expected / distinct blocks received */
    uint16_t seen;               /* bitmap — a duplicate must not count twice */
    uint16_t flagged;            /* bitmap of blocks that arrived with FrameProperty bit 6 (SCT failed validation) */
    uint32_t src, dst;
    uint8_t  group, active;
    uint8_t  resp_req, sap, ns;  /* header A bit (response requested) + SAP + N(S), for the Response */
    uint32_t n_hdr, n_blk, n_done, n_dup, n_stray, n_bad_hdr, n_overrun;
} ctlb_rx;

static void ctlb_rx_init(ctlb_rx *r)
{
    unsigned i;
    for (i = 0; i < CTLB_RX_BUF; i++) r->buf[i] = 0;
    r->want = r->got = 0; r->seen = 0; r->flagged = 0; r->src = r->dst = 0; r->group = r->active = 0;
    r->resp_req = r->sap = r->ns = 0;
    r->n_hdr = r->n_blk = r->n_done = r->n_dup = r->n_stray = r->n_bad_hdr = r->n_overrun = 0;
}

/* A header starts a new message. A second header mid-message abandons the first — the far end
 * restarted, and holding half of a superseded message is worse than dropping it. */
static int ctlb_rx_header(ctlb_rx *r, const uint8_t *h)
{
    uint32_t dst, src; uint8_t blocks, group;
    if (!ctlb_hdr_parse(h, &dst, &src, &blocks, &group)) { r->n_bad_hdr++; return 0; }
    r->want = blocks; r->got = 0; r->seen = 0; r->flagged = 0;
    r->src = src; r->dst = dst; r->group = group; r->active = 1;
    r->resp_req = (uint8_t)((h[0] & CTLB_HDR_A) ? 1u : 0u);   /* the sender asked for a Response */
    r->sap      = (uint8_t)(h[1] >> 4);
    r->ns       = (uint8_t)((h[9] >> 4) & 7u);                  /* the sender's N(S), echoed in the ACK */
    r->n_hdr++;
    return 1;
}

/* Feed one confirmed data block. A confirmed block carries its own position: byte0 bits 7-1 = the Data Block Serial
 * Number. So its 10 payload octets (blk[2..11]) go at buf[DBSN*10], independent of arrival order — a retransmitted or
 * reordered block lands where it belongs. blk[0] bit0 + blk[1] are the SCT's CRC-9 and are ignored here.
 * Note: the SCT delivers a block whose CRC-9 failed too, with FrameProperty bit 6 set (0x47). Accepting it anyway is
 * stock behaviour: stock's decoder places the block by position with no bit-6 test and lets the whole-message CRC-32
 * judge; here the CMAC judges. The pump records which blocks came in flagged (`flagged`), so `seen` is not misread as
 * "arrived clean". `idx` (arrival order) is advisory only. Returns 1 when every declared block is in. */
static int ctlb_rx_block(ctlb_rx *r, const uint8_t *blk, unsigned idx)
{
    unsigned i, dbsn = (unsigned)(blk[0] >> 1) & 0x7Fu;
    (void)idx;
    if (!r->active)              { r->n_stray++;   return 0; }   /* a block with no header */
    if (dbsn >= r->want)         { r->n_overrun++; return 0; }
    if (r->seen & (1u << dbsn))  { r->n_dup++;     return 0; }
    for (i = 0; i < CTLB_CONF_PAY; i++) r->buf[dbsn * CTLB_CONF_PAY + i] = blk[2 + i];
    r->seen = (uint16_t)(r->seen | (1u << dbsn));
    r->got++;
    r->n_blk++;
    if (r->got >= r->want) { r->active = 0; r->n_done++; return 1; }
    return 0;
}

static unsigned ctlb_rx_len(const ctlb_rx *r) { return (unsigned)r->want * CTLB_CONF_PAY; }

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

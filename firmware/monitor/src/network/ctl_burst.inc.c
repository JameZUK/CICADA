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
 * SCT checks each block's CRC-9 and flags a failed block rather than dropping it (but delivers every CRC-9 as zero and flags
 * good blocks too: #129 S2a — so transport v2 below gives every block its own CRC-16); the CMAC judges the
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

/* Returns 1 for a preamble CSBK this radio would have built. The opcode test is stock's `burst[2] & 0x3f == 0x3d`.
 * The RX side names a message by its preambles when the header is lost (#172, ctlb_pre_note); the header is still
 * what opens a message whenever it arrives. */
static int ctlb_preamble_parse(const uint8_t p[CTLB_CSBK_LEN], uint32_t *dst, uint32_t *src,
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

/* Confirmed data: 10 payload octets/block + the SCT's 4-octet full-message CRC-32 (as stock). */
static unsigned ctlb_blocks_for(unsigned len)
{ return (len + CTLB_CRC_LEN + CTLB_CONF_PAY - 1u) / CTLB_CONF_PAY; }

/* DMR Pad Octet Count = blocks*payload - (len + CRC), the header byte1 low nibble (as stock). */
static unsigned ctlb_pad_octets(unsigned len)
{ return ctlb_blocks_for(len) * CTLB_CONF_PAY - (len + CTLB_CRC_LEN); }

/* v1's control block (10 payload octets, no check of its own) is gone: every control message and pairing frame airs
 * as transport v2's rows (below, #146). A confirmed block's layout is unchanged: DBSN<<1 with the CRC-9 slot zero, then
 * the 10 payload octets; the SCT fills the CRC-9 and the message's CRC-32. */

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
 * u / CTLB_BULK_UNITS_SEG, DBSN u % CTLB_BULK_UNITS_SEG.
 *
 * PARITY UNITS (#146, the plan's S3; operator 2026-12-07: "~32 repair units for the key blob"). After the blob's n data
 * units come CTLB_BULK_PAR more: each byte column of the n units is a systematic Reed-Solomon codeword (crypto-core
 * fec.c), so ANY n of the n + 32 units rebuild the blob. Units n .. n+31 are the parity, aired and checked exactly like
 * data units (same CRC-16 over session, segment, index), so they fill the last segment's spare indices: a 1,584-byte blob
 * is 198 + 32 = 230 units in segments of 63/63/63/41, +32 blocks (~1.9 s) per airing. Every airing carries the SAME
 * parity (the receiver keeps units across airings, so a repeat of a unit it lacks is what it needs). Without it a unit
 * lost on every airing stalled a pairing at 197 of 198 through four airings (#139). A receiver built before this treats
 * a parity block as a CRC miss (its last segment ends at index 9), and this receiver rebuilds nothing from a sender
 * without parity — both still complete from the 198 data units, so neither ever mixes data with a stranger's parity. */
#include "fec.h"                                                          /* the Reed-Solomon coder: bulk parity, v2 rows */
#define CTLB_SAP_BULK       0x90u                                         /* SAP 9, byte1's high nibble */
#define CTLB_BULK_UNIT      8u                                            /* blob bytes per block */
#define CTLB_BULK_UNITS_SEG 63u                                           /* unit blocks per segment; + the CRC-32 one */
#define CTLB_BULK_MAX       1600u                                         /* ek or ct (1,568) + its trailer (16) */
#define CTLB_BULK_PAR       32u                                           /* parity units after the data units */
#define CTLB_BULK_PARB      (CTLB_BULK_PAR * CTLB_BULK_UNIT)              /* their bytes: what a sender holds */
#define CTLB_BULK_NUNITS(len) (((len) + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT)   /* data units: what the blob needs */
#define CTLB_BULK_TUNITS(len) (CTLB_BULK_NUNITS(len) + CTLB_BULK_PAR)              /* units aired: data + parity */
#define CTLB_BULK_NSEG(len)  ((CTLB_BULK_TUNITS(len) + CTLB_BULK_UNITS_SEG - 1u) / CTLB_BULK_UNITS_SEG)
_Static_assert(CTLB_BULK_UNIT + 2u == CTLB_CONF_PAY, "a unit and its CRC-16 fill a confirmed block's payload");
_Static_assert(CTLB_BULK_NSEG(CTLB_BULK_MAX) <= 8u, "a segment's index travels in the 3-bit N(S)");
_Static_assert(CTLB_BULK_UNITS_SEG + 1u <= 128u, "a block's index in its segment travels in the 7-bit DBSN");
_Static_assert(CTLB_BULK_TUNITS(CTLB_BULK_MAX) <= AESFH_RS_MAXN && CTLB_BULK_PAR <= AESFH_RS_MAXSYM
               && CTLB_BULK_UNIT <= AESFH_RS_MAXW, "a blob's units with their parity are one Reed-Solomon codeword");
/* a blob aired after the message: its data, and its CTLB_BULK_PAR parity units (ctlb_bulk_par_make) — a tail without
 * parity is refused at TX: its receiver would park zeros as parity and rebuild garbage */
typedef struct ctlb_bulk_tail { const uint8_t *data; unsigned len; uint8_t sess; const uint8_t *par; } ctlb_bulk_tail;

/* CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over a block's IDENTITY (`npre` bytes both ends know and never air) and
 * its 8-byte unit: an RF check, not a MAC — the CMAC, the pairing's transcript hash and key confirmation are what an
 * attacker meets. The ONE block check of the transport (#146, P1): the key blob's units and v2's message rows. */
static uint16_t ctlb_row_crc(const uint8_t *pre, unsigned npre, const uint8_t *unit)
{
    uint16_t c = 0xFFFFu; unsigned i, b;
    for (i = 0; i < npre + CTLB_BULK_UNIT; i++) {
        const uint8_t x = i < npre ? pre[i] : unit[i - npre];
        c = (uint16_t)(c ^ ((uint16_t)x << 8));
        for (b = 0; b < 8u; b++) c = (uint16_t)((c & 0x8000u) ? (((unsigned)c << 1) ^ 0x1021u) : ((unsigned)c << 1));
    }
    return c;
}
/* a key-blob unit's: its identity is (session, segment, index) */
static uint16_t ctlb_bulk_crc(uint8_t sess, unsigned seg, unsigned idx, const uint8_t *unit)
{
    uint8_t pre[3];
    pre[0] = sess; pre[1] = (uint8_t)seg; pre[2] = (uint8_t)idx;
#ifdef CTLB_FAULT_BULK_CRC_NO_SEG      /* R-C3: the CRC ignores the segment (a header-less block lands anywhere) */
    pre[1] = 0u;
#endif
    return ctlb_row_crc(pre, 3u, unit);
}
/* The parity units of a len-byte blob, written to par (CTLB_BULK_PARB bytes). The blob is read as whole 8-byte units:
 * the caller's buffer holds CTLB_BULK_NUNITS(len) * 8 bytes, zero past len — the bytes block_fill airs. 0, or -1 on a
 * length the code cannot carry (nothing written). Once per blob, not per airing: 198 x 32 x 8 products, a few ms. */
static int ctlb_bulk_par_make(const uint8_t *data, unsigned len, uint8_t *par)
{
    if (!data || !par || len == 0u || len > CTLB_BULK_MAX) return -1;
    return aesfh_rs_encode(data, CTLB_BULK_NUNITS(len), CTLB_BULK_UNIT, CTLB_BULK_UNIT, par, CTLB_BULK_PAR, CTLB_BULK_UNIT);
}
/* the unit blocks in segment s of a len-byte blob, parity included (0 past the last) */
static unsigned ctlb_bulk_seg_units(unsigned len, unsigned s)
{
#ifndef CTLB_FAULT_BULK_NO_PAR_UNITS      /* R-C3: the segments end at the data -> ctlbursthost t_bulk_par FAILS */
    unsigned n = CTLB_BULK_TUNITS(len), off = s * CTLB_BULK_UNITS_SEG;
#else
    unsigned n = CTLB_BULK_NUNITS(len), off = s * CTLB_BULK_UNITS_SEG;
#endif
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
/* block i of segment s: unit s*63+i with its CRC-16 — a data unit, or past them a parity unit — or, past the units,
 * the block the SCT's CRC-32 fills (zeros) */
static void ctlb_bulk_block_fill(uint8_t out[CTLB_BLK_LEN], const ctlb_bulk_tail *bt, unsigned s, unsigned i)
{
    unsigned j, u = s * CTLB_BULK_UNITS_SEG + i, nd = CTLB_BULK_NUNITS(bt->len);
    uint16_t c;
    out[0] = (uint8_t)((i & 0x7Fu) << 1);     /* DBSN<<1; bit0 left 0 for the SCT's CRC-9 */
    out[1] = 0u;
    for (j = 2; j < CTLB_BLK_LEN; j++) out[j] = 0u;
    if (i >= ctlb_bulk_seg_units(bt->len, s)) return;
    for (j = 0; j < CTLB_BULK_UNIT; j++) {
        unsigned at = u * CTLB_BULK_UNIT + j;
        if (u < nd) out[2 + j] = at < bt->len ? bt->data[at] : 0u;
        else        out[2 + j] = bt->par ? bt->par[(u - nd) * CTLB_BULK_UNIT + j] : 0u;   /* refused at TX when 0 */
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
#define CTLB_BULK_UNITS_MAX CTLB_BULK_TUNITS(CTLB_BULK_MAX)            /* 232: 200 data + 32 parity */
#define CTLB_BULK_SEGS      CTLB_BULK_NSEG(CTLB_BULK_MAX)              /* 4 */
#define CTLB_BULK_MAP       ((CTLB_BULK_UNITS_MAX + 7u) / 8u)
#define CTLB_BULK_CUR_NONE  0xFFu      /* not in a bulk train */
#define CTLB_BULK_CUR_ANY   0xFEu      /* in a bulk train whose segment is unknown (its header was flagged or odd) */
typedef struct {
    uint8_t  unit[CTLB_BULK_UNITS_MAX][CTLB_BULK_UNIT];  /* the blob, in order: unit u at [u]; then its parity units */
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
/* units parked of the park's blob, parity included: the blob can be rebuilt once this reaches CTLB_BULK_NUNITS(p->len)
 * (any n of the n + 32), and the wizard's "Receiving key N%" is this share of n */
static unsigned ctlb_bulk_have(const ctlb_bulk_park *p)
{ unsigned u, n = 0u; for (u = 0; u < CTLB_BULK_TUNITS(p->len); u++) n += (unsigned)ctlb_bulk_seen(p, u); return n; }
/* every DATA unit parked: the blob is in the park as aired, nothing to rebuild */
static int ctlb_bulk_data_whole(const ctlb_bulk_park *p)
{ unsigned u; for (u = 0; u < CTLB_BULK_NUNITS(p->len); u++) if (!ctlb_bulk_seen(p, u)) return 0; return p->len != 0u; }
static const uint8_t *ctlb_bulk_row_at(void *ctx, unsigned pos)   /* the decoder's view of the park: 0 = an erasure */
{ const ctlb_bulk_park *p = (const ctlb_bulk_park *)ctx; return ctlb_bulk_seen(p, pos) ? p->unit[pos] : 0; }
/* Rebuild the data units the park lacks from the parity units it holds, IN PLACE (the decoder computes every syndrome
 * before it writes, and writes only the erased data rows — a held row is copied onto itself). Returns how many data
 * units were rebuilt (0: none were missing), or -1 when fewer than n units are parked (nothing written). The caller
 * DISARMS the park first (ctlb_bulk_disarm): a unit the RX thread parks meanwhile would change the decoder's erasures
 * between its passes. A unit a CRC-16 let in wrong rebuilds wrong data — the blob's own trailer hash is the judge, as for
 * a blob that arrived whole. ~650 B of stack (fec.c), on the console thread. */
static int ctlb_bulk_rebuild(ctlb_bulk_park *p)
{
    unsigned u, nd = CTLB_BULK_NUNITS(p->len), miss = 0u;
    if (!p->len) return -1;
    for (u = 0; u < nd; u++) miss += (unsigned)!ctlb_bulk_seen(p, u);
    if (!miss) return 0;
    if (ctlb_bulk_have(p) < nd) return -1;
#ifndef CTLB_FAULT_BULK_REBUILD_NOP     /* R-C3: "rebuilt" without decoding -> ctlbursthost t_bulk_par FAILS */
    if (aesfh_rs_decode(nd, CTLB_BULK_PAR, CTLB_BULK_UNIT, ctlb_bulk_row_at, p, p->unit[0], CTLB_BULK_UNIT) != 0) return -1;
#endif
    for (u = 0; u < nd; u++) p->seen[u >> 3] = (uint8_t)(p->seen[u >> 3] | (1u << (u & 7u)));
    return (int)miss;
}
/* Which PARKED parity units differ from the parity the blob must carry: one bit per parity unit (a unit not parked is
 * not judged). The blob comes as a byte generator — `ctl bulk` checks against its test pattern, which is in no memory —
 * so each byte column is rebuilt on the stack and encoded (~0.3 KB). A parity unit a CRC-16 let in wrong is invisible
 * to a check of the data units alone, and it is the unit that makes a rebuild wrong (#160). Console thread. */
_Static_assert(CTLB_BULK_PAR <= 32u, "one bit per parity unit");
static uint32_t ctlb_bulk_par_bad(const ctlb_bulk_park *p, uint8_t (*byte)(unsigned at, unsigned arg), unsigned arg)
{
    uint8_t col[CTLB_BULK_UNITS_MAX], par[CTLB_BULK_PAR];
    unsigned j, u, nd = CTLB_BULK_NUNITS(p->len);
    uint32_t bad = 0u;
    if (p->len == 0u || p->len > CTLB_BULK_MAX) return 0u;              /* nothing armed: nothing parked to judge */
    for (j = 0; j < CTLB_BULK_UNIT; j++) {
        for (u = 0; u < nd; u++) { unsigned at = u * CTLB_BULK_UNIT + j; col[u] = at < p->len ? byte(at, arg) : 0u; }
        if (aesfh_rs_encode(col, nd, 1u, 1u, par, CTLB_BULK_PAR, 1u) != 0) return 0xFFFFFFFFu;   /* cannot: len checked */
        for (u = 0; u < CTLB_BULK_PAR; u++)
#ifndef CTLB_FAULT_BULK_PARBAD_BLIND    /* R-C3: parity units never judged -> ctlbursthost t_bulk_par FAILS */
            if (ctlb_bulk_seen(p, nd + u) && p->unit[nd + u][j] != par[u]) bad |= 1u << u;
#else
            (void)par;
#endif
    }
    return bad;
}
/* The units the park still lacks: their count, and the first `max` of them by index into out[]. #139: a join stalled
 * one unit short through four airings (197 of 198 parked, 489 duplicates) — a unit lost every airing is systematic, and
 * WHICH unit (a block position, or the bytes it carries) is the next question; the count alone cannot answer it. */
static unsigned ctlb_bulk_missing(const ctlb_bulk_park *p, uint8_t *out, unsigned max)
{
    unsigned u, n = 0u;
    for (u = 0; u < CTLB_BULK_TUNITS(p->len); u++)
#ifndef CTLB_FAULT_MISS_COUNTS_SEEN        /* R-C3: the list names the units it HAS -> ctlbursthost t_bulk_route FAILS */
        if (!ctlb_bulk_seen(p, u)) { if (n < max) out[n] = (uint8_t)u; n++; }
#else
        if (ctlb_bulk_seen(p, u)) { if (n < max) out[n] = (uint8_t)u; n++; }
#endif
    return n;
}


/* ══ TRANSPORT v2 (#146, operator 2026-12-07): every block checks itself; Reed-Solomon parity rebuilds what is lost ══
 * WHY. The SCT delivers every CRC-9 as zero and marks good and bad blocks alike (#129 S2a), so v1 can judge only a whole
 * message (the CMAC, the pairing frame's sum): one damaged or missing block loses the message, and reassembly that trusts
 * the header and the DBSN let a half-built message absorb a later over's blocks ("complete" garbage, 2026-12-07). The
 * operator: "it needs to have error correction, it should have a checksum on blocks".
 * THE FORMAT. A len-byte message is k = ceil(len/8) DATA ROWS of 8 bytes (zero-padded); each byte column across the rows
 * is one Reed-Solomon codeword (crypto-core fec.h) with CTLB_V2_NSYM(k) parity rows. A row airs as one confirmed block:
 * DBSN = its position in the codeword, payload = its 8 bytes + a CRC-16 (ctlb_row_crc) over the message's IDENTITY
 * (sender ID, N(S), k) and the row's position. One airing is k + 3 rows and then the block the SCT's CRC-32 fills: the
 * first airing the k data rows and parity rows 0..2, every RETRY k + 3 FRESH parity rows (ctlb_v2_row), so each block a
 * retry delivers is new. The receiver keeps every row whose CRC checks, across airings of one identity, and decodes as
 * soon as it holds k (any k rebuild the message: any 3 lost per airing, or more made up by the next airing). The header
 * is stock's with SAP 10 (v1 control is SAP 4) and blocks-to-follow = k + 4, so k travels in it.
 * DELIBERATE DEVIATION (R-R2). The burst formats — FrameProperty, DataLength, the preamble, the header's layout — stay
 * stock's; the block contents and the SAP are ours. Stock relies on the SCT's CRC-9 and CRC-32, which the MCU cannot see
 * (measured, #129 S2a), and never airs its SACK bitmap. Better: v1's measured losses (#88 ~1 in 20 messages at Very Low,
 * #139 one unit short through four airings, the joins of 2026-12-07). Measured: #146 S5, A/B against v1.2.0. Way back:
 * git and the version (a v1 radio is told by its SAP). */
#define CTLB_SAP_V2        0xA0u   /* SAP 10, byte1's high nibble: a v2 message */
/* S3: a PAIRING frame (OFFER / REPLY / CONFIRM) is a v2 message in its own identity space — SAP 11 on the air and bit 7
 * of its N(S) in every row's CRC — so it can keep ONE identity across all its re-airs (fixed N(S) per frame kind, the
 * airing index advancing: each re-air adds fresh parity rows to those already held) without ever matching a control
 * message's rows. The flag travels in the N(S) byte everywhere above the wire (ctlb_tx_over's `ns`, an identity's `ns`). */
#define CTLB_SAP_V2P       0xB0u   /* SAP 11: a v2 pairing frame */
#define CTLB_NS_PAIR       0x80u   /* an identity's N(S) with this bit is a pairing frame's */
#define CTLB_SAP_V1CTL     CTLB_HDR_SAP   /* v1 control's SAP 4: a radio not yet updated — counted, never decoded */
#define CTLB_V2_PAR        3u      /* parity rows per airing on top of the k data rows (operator 2026-12-07) */
#define CTLB_V2_AIRS       5u      /* airings whose rows all differ: the ARQ's 5 tries; later airings cycle */
#define CTLB_V2_MAXK       ((CTLB_MAX_MSG + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT)   /* 10 rows: a 76-byte message */
#define CTLB_V2_NSYM(k)    (CTLB_V2_PAR + (CTLB_V2_AIRS - 1u) * ((k) + CTLB_V2_PAR))
#define CTLB_V2_ROWS(k)    ((k) + CTLB_V2_PAR)            /* rows per airing */
#define CTLB_V2_BLOCKS(k)  (CTLB_V2_ROWS(k) + 1u)         /* + the block the SCT's CRC-32 fills */
#define CTLB_V2_TAIL_DBSN  0x7Fu   /* that block's DBSN: never a row's (rows <= 64) */
#define CTLB_V2_PAD        (CTLB_CONF_PAY - CTLB_CRC_LEN) /* the header's pad count: the CRC block's 6 unused octets */
#define CTLB_V2_HOLD_MS    40000u  /* an identity's rows are kept this long: the ARQ's 5 x 7.5 s and a margin */
_Static_assert(CTLB_V2_NSYM(CTLB_V2_MAXK) <= AESFH_RS_MAXSYM, "the coder's parity bound (fec.h)");
_Static_assert(CTLB_V2_MAXK + CTLB_V2_NSYM(CTLB_V2_MAXK) < CTLB_V2_TAIL_DBSN, "a row's position travels in the DBSN");
_Static_assert(CTLB_V2_MAXK <= 15u, "k travels in the identity's low nibble");

/* The codeword position of row block i (0 .. k+2) of airing `air`: the first airing the data rows and parity rows 0..2,
 * airing a (1..4) parity rows 3 + (a-1)(k+3) onwards — all different, so a retry never repeats a block. */
static unsigned ctlb_v2_row(unsigned k, unsigned air, unsigned i)
{
    const unsigned a = air % CTLB_V2_AIRS;
#ifndef CTLB_FAULT_V2_RETRY_REPEATS      /* R-C3: a retry re-airs the first airing's rows -> ctlbursthost t_v2_fresh FAILS */
    if (a == 0u) return i;
    return k + CTLB_V2_PAR + (a - 1u) * CTLB_V2_ROWS(k) + i;
#else
    (void)a; (void)k; return i;
#endif
}
/* A row's CRC identity: (sender ID, N(S) | k, its position) — known to both ends, never aired. */
static unsigned ctlb_v2_pre(uint8_t pre[5], uint32_t src, uint8_t ns, unsigned k, unsigned row)
{
    pre[0] = (uint8_t)(src >> 16); pre[1] = (uint8_t)(src >> 8); pre[2] = (uint8_t)src;
    pre[3] = (uint8_t)((ns & CTLB_NS_PAIR) | ((ns & 7u) << 4) | (k & 0x0Fu)); pre[4] = (uint8_t)row;
#ifdef CTLB_FAULT_V2_PAIR_SHARES_ID      /* R-C3: a pairing frame's rows check as a control message's -> ctlbursthost t_v2_pair FAILS */
    pre[3] = (uint8_t)(pre[3] & 0x7Fu);
#endif
#ifdef CTLB_FAULT_V2_CRC_NO_ID           /* R-C3: the CRC ignores the sender and N(S) -> ctlbursthost t_v2_identity FAILS */
    pre[0] = pre[1] = pre[2] = 0u; pre[3] = (uint8_t)(k & 0x0Fu);
#endif
    return 5u;
}

/* the header: stock's, SAP 10, blocks-to-follow k + 4; A (a Response is owed) only for a message under ARQ */
static void ctlb_v2_hdr_build(uint8_t h[CTLB_HDR_LEN], uint32_t dst, uint32_t src, unsigned k, uint8_t ns, int group,
                              int resp)
{
    ctlb_hdr_build(h, dst, src, (uint8_t)CTLB_V2_BLOCKS(k), group);
    if (!resp) h[0] = (uint8_t)(h[0] & (uint8_t)~CTLB_HDR_A);
    h[1] = (uint8_t)(((ns & CTLB_NS_PAIR) ? CTLB_SAP_V2P : CTLB_SAP_V2) | (CTLB_V2_PAD & 0x0Fu));
    ctlb_hdr_set_ns(h, ns);
}
/* 1 = a v2 header, its fields filled; 0 = anything else (v1, bulk, a Response, a malformed count) */
static int ctlb_v2_hdr_parse(const uint8_t h[CTLB_HDR_LEN], uint32_t *dst, uint32_t *src, unsigned *k, uint8_t *ns,
                             uint8_t *group, uint8_t *resp)
{
    unsigned btf; const uint8_t sap = (uint8_t)(h[1] & 0xF0u);
    if ((h[0] & 0x0Fu) != CTLB_DPF_CONFIRMED || (sap != CTLB_SAP_V2 && sap != CTLB_SAP_V2P)) return 0;
    btf = h[8] & 0x7Fu;
    if (btf < CTLB_V2_BLOCKS(1u) || btf > CTLB_V2_BLOCKS(CTLB_V2_MAXK)) return 0;
    *k     = btf - CTLB_V2_PAR - 1u;
    *group = (uint8_t)((h[0] & 0x80u) ? 1u : 0u);
    *resp  = (uint8_t)((h[0] & CTLB_HDR_A) ? 1u : 0u);
    *dst   = ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 8) | h[4];
    *src   = ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
    *ns    = (uint8_t)(((h[9] >> 4) & 7u) | (sap == CTLB_SAP_V2P ? CTLB_NS_PAIR : 0u));
    return 1;
}

/* Airing `air` of a len-byte message as blocks: k + 3 rows (12 bytes each, DBSN<<1 with the CRC-9 slot zero, as
 * a confirmed block always is) and then the SCT's CRC-32 block. Its parity rows are consecutive, so one aesfh_rs_encode_rows pass
 * makes them. Returns the block count, 0 on a bad length (nothing to air). */
static unsigned ctlb_v2_blocks(uint8_t out[][CTLB_BLK_LEN], const uint8_t *msg, unsigned len, uint32_t src, uint8_t ns,
                               unsigned air)
{
    uint8_t d[CTLB_V2_MAXK * CTLB_BULK_UNIT], par[CTLB_V2_ROWS(CTLB_V2_MAXK) * CTLB_BULK_UNIT], pre[5];
    unsigned k, i, j, r0, pfirst;
    if (!msg || len == 0u || len > CTLB_MAX_MSG) return 0u;
    k = (len + CTLB_BULK_UNIT - 1u) / CTLB_BULK_UNIT;
    for (i = 0; i < k * CTLB_BULK_UNIT; i++) d[i] = i < len ? msg[i] : 0u;
    r0 = ctlb_v2_row(k, air, 0u);
    pfirst = r0 < k ? 0u : r0 - k;
    if (aesfh_rs_encode_rows(d, k, CTLB_BULK_UNIT, CTLB_BULK_UNIT, CTLB_V2_NSYM(k), pfirst,
                             r0 < k ? CTLB_V2_PAR : CTLB_V2_ROWS(k), par, CTLB_BULK_UNIT) != 0) return 0u;
    for (i = 0; i < CTLB_V2_ROWS(k); i++) {
        const unsigned r = ctlb_v2_row(k, air, i);
        const uint8_t *row = r < k ? d + r * CTLB_BULK_UNIT : par + (r - k - pfirst) * CTLB_BULK_UNIT;
        uint16_t c;
        out[i][0] = (uint8_t)((r & 0x7Fu) << 1); out[i][1] = 0u;
        for (j = 0; j < CTLB_BULK_UNIT; j++) out[i][2 + j] = row[j];
        c = ctlb_row_crc(pre, ctlb_v2_pre(pre, src, ns, k, r), out[i] + 2);
        out[i][2 + CTLB_BULK_UNIT] = (uint8_t)(c >> 8); out[i][3 + CTLB_BULK_UNIT] = (uint8_t)c;
    }
    out[i][0] = (uint8_t)(CTLB_V2_TAIL_DBSN << 1);
    for (j = 1; j < CTLB_BLK_LEN; j++) out[i][j] = 0u;
    return CTLB_V2_BLOCKS(k);
}

/* ── v2 receive: by identity; only rows whose CRC checks are kept ──────────────────────────────────────────────
 * Two slots (S3): the one a message is delivered from, and a SHELF. A part-built message another identity's header
 * interrupts is shelved, not dropped — a join's CONFIRM re-airs are interleaved with the master's plan-handover messages
 * (2026-12-07), and the one slot dropped a part-built CONFIRM at every handover header. A header or a row of the shelved
 * identity brings it back. A pairing frame's identity also outranks a control message's on the shelf: control has the
 * ARQ's fresh airings, and the CONFIRM is what a join loses. The shelf also takes an EXPECTED identity (ctlb_rx_expect: the
 * joiner waiting for its CONFIRM knows the sender, the kind and the length), so rows of an airing whose header was lost
 * are placed by their CRC all the same — the joiner lost the header of 5 of 6 CONFIRM airings while the rows arrived. */
typedef struct {
    uint32_t src, dst, t0;               /* the identity's sender and addressee; its first header's time (ms) */
    uint8_t  ns, k, active, group, resp, held, sap, len, par;   /* sap: the header's (the Response echoes it); len: delivered; par: it needed a parity row */
    uint8_t  how;                        /* how it opened: by its header, by an expectation (CTLB_V2_NOHDR), or _AGAIN */
    uint8_t  pos[CTLB_V2_MAXK];          /* the codeword position of each row held */
    union {                              /* the rows held — and, once decoded, the message itself (len bytes) */
        uint8_t row[CTLB_V2_MAXK][CTLB_BULK_UNIT];
        uint8_t buf[CTLB_V2_MAXK * CTLB_BULK_UNIT];
    };
    uint16_t n_hdr, n_retry, n_row, n_bad, n_dup, n_stray, n_tail, n_done, n_rebuilt, n_fail, n_oldver, n_lost;
    uint16_t n_late;                     /* rows of the message just delivered (its parity, its tail): not strays */
    uint16_t n_shelf, n_swap, n_shelved; /* rows placed on the shelf; messages brought back from it; messages put on it */
    uint16_t n_nohdr, n_again;           /* messages opened with no header: by the expected peer's row; a retry of the one delivered */
    uint16_t n_pre;                      /* ... and by the sender its over's preambles named (#172) */
} ctlb_v2_rx;
/* NOHDR: an expectation's identity, no header of it heard; AGAIN: a retry of the one delivered; PRE: named by its preambles */
enum { CTLB_V2_BY_HDR = 0, CTLB_V2_NOHDR, CTLB_V2_AGAIN, CTLB_V2_PRE };
#define CTLB_V2_PART __builtin_offsetof(ctlb_v2_rx, n_hdr)   /* a message's part of a slot: what a swap moves */
static ctlb_v2_rx g_ctlb_v2_shelf;       /* the second slot: only its message part is used */
static void ctlb_v2_swap(ctlb_v2_rx *s)
{
    unsigned char *a = (unsigned char *)s, *b = (unsigned char *)&g_ctlb_v2_shelf, t; unsigned i;
    for (i = 0; i < CTLB_V2_PART; i++) { t = a[i]; a[i] = b[i]; b[i] = t; }
}
static void ctlb_v2_shelve(ctlb_v2_rx *s)  /* the slot's message onto the shelf (the shelf's is dropped) */
{
    const unsigned char *a = (const unsigned char *)s; unsigned char *b = (unsigned char *)&g_ctlb_v2_shelf; unsigned i;
    for (i = 0; i < CTLB_V2_PART; i++) b[i] = a[i];
}
/* the identity held by slot `h`, still young (CTLB_V2_HOLD_MS since its last header, row or expectation) */
static int ctlb_v2_is(const ctlb_v2_rx *h, uint32_t src, uint8_t ns, unsigned k, uint32_t now_ms)
{ return h->active && h->src == src && h->ns == ns && h->k == k && (uint32_t)(now_ms - h->t0) < CTLB_V2_HOLD_MS; }
static int ctlb_v2_young(const ctlb_v2_rx *h, uint32_t now_ms) { return h->active && (uint32_t)(now_ms - h->t0) < CTLB_V2_HOLD_MS; }

/* A header names an identity. The same one, still held and young — in the slot, or on the shelf, which then comes back
 * — is a retry: its rows add to those held. Any other starts a new message; a part-built one in the slot goes onto the
 * shelf (whatever the shelf held is counted `lost` if it had rows), or is itself counted `lost` when the shelf holds a
 * young pairing frame and it is not one. Returns 2 a retry, 1 a new message, 0 not a v2 header (a v1 control header is
 * counted `oldver`). */
static void ctlb_v2_rx_open(ctlb_v2_rx *s, uint32_t dst, uint32_t src, unsigned k, uint8_t ns, uint8_t grp, uint8_t resp,
                            uint8_t sap, uint32_t now_ms);
static int ctlb_v2_rx_header(ctlb_v2_rx *s, const uint8_t h[CTLB_HDR_LEN], uint32_t now_ms)
{
    uint32_t dst, src; unsigned k; uint8_t ns, grp, resp;
    if (!ctlb_v2_hdr_parse(h, &dst, &src, &k, &ns, &grp, &resp)) {
        if ((h[0] & 0x0Fu) == CTLB_DPF_CONFIRMED && (h[1] & 0xF0u) == CTLB_SAP_V1CTL) s->n_oldver++;
        return 0;
    }
    s->n_hdr++;
    /* a retry — of the message in the slot, or of the shelved one, which comes back — refreshes the identity's age: a
     * pairing frame's re-airs come ~15-40 s apart for as long as the exchange runs */
    if (ctlb_v2_is(s, src, ns, k, now_ms)) { s->t0 = now_ms; s->n_retry++; s->how = CTLB_V2_BY_HDR; return 2; }
#ifndef CTLB_FAULT_V2_NO_SHELF           /* R-C3: a shelved message is never brought back -> ctlbursthost t_v2_shelf FAILS */
    if (ctlb_v2_is(&g_ctlb_v2_shelf, src, ns, k, now_ms)) {
        ctlb_v2_swap(s); s->t0 = now_ms; s->n_retry++; s->n_swap++; s->how = CTLB_V2_BY_HDR; return 2; }
#endif
#ifdef CTLB_FAULT_V2_KEEPS_ROWS          /* R-C3: a new message keeps the old one's rows -> ctlbursthost t_v2_stale FAILS */
    if (s->active) { s->src = src; s->dst = dst; s->ns = ns; s->k = (uint8_t)k; s->group = grp; s->resp = resp; return 1; }
#endif
    ctlb_v2_rx_open(s, dst, src, k, ns, grp, resp, (uint8_t)(h[1] >> 4), now_ms);
    return 1;
}
/* A new message in the slot: its identity, no rows yet. A part-built one there is shelved rather than lost — unless the
 * shelf holds a young pairing frame and this one is not (the CONFIRM is what a join loses; a control message has the ARQ's
 * fresh airings). A header opens one (ctlb_v2_rx_header), and so does a row of the expected peer whose header was lost
 * (ctlb_v2_rx_block). */
static void ctlb_v2_rx_open(ctlb_v2_rx *s, uint32_t dst, uint32_t src, unsigned k, uint8_t ns, uint8_t grp, uint8_t resp,
                            uint8_t sap, uint32_t now_ms)
{
    if (s->active && s->held) {
        const ctlb_v2_rx *sh = &g_ctlb_v2_shelf;
#ifndef CTLB_FAULT_V2_NO_RANK            /* R-C3: a control message evicts a pairing frame from the shelf -> ctlbursthost t_v2_rank FAILS */
        if (ctlb_v2_young(sh, now_ms) && (sh->ns & CTLB_NS_PAIR) && !(s->ns & CTLB_NS_PAIR)) s->n_lost++;
        else
#endif
        {
            if (ctlb_v2_young(sh, now_ms) && sh->held) s->n_lost++;
            ctlb_v2_shelve(s); s->n_shelved++;
        }
    }
    s->src = src; s->dst = dst; s->ns = ns; s->k = (uint8_t)k; s->group = grp; s->resp = resp;
    s->sap = sap; s->len = 0u; s->how = CTLB_V2_BY_HDR;
    s->held = 0u; s->active = 1u; s->t0 = now_ms;
}
/* A row's CRC against the identity slot `h` names (held or not): 1 when it is that message's row */
static int ctlb_v2_row_ok(const ctlb_v2_rx *h, const uint8_t blk[CTLB_BLK_LEN], unsigned r)
{
    uint8_t pre[5];
    return h->k && r < (unsigned)h->k + CTLB_V2_NSYM(h->k)
        && ctlb_row_crc(pre, ctlb_v2_pre(pre, h->src, h->ns, h->k, r), blk + 2)
           == (uint16_t)(((uint16_t)blk[2 + CTLB_BULK_UNIT] << 8) | blk[3 + CTLB_BULK_UNIT]);
}
/* keep row r (its CRC already checked against h's identity): 2 the k-th row, 1 kept, 0 a duplicate / one too many */
static int ctlb_v2_keep(ctlb_v2_rx *h, ctlb_v2_rx *cnt, const uint8_t blk[CTLB_BLK_LEN], unsigned r)
{
    unsigned j;
    for (j = 0; j < h->held; j++) if (h->pos[j] == r) { cnt->n_dup++; return 0; }
    if (h->held >= h->k) return 0;
    h->pos[h->held] = (uint8_t)r;
    for (j = 0; j < CTLB_BULK_UNIT; j++) h->row[h->held][j] = blk[2 + j];
    h->held++; cnt->n_row++;
    return h->held == h->k ? 2 : 1;
}
/* #165: the PEER a pairing's joiner waits on. Its peer's plan handover comes to it alone, under the ARQ, from a sender
 * it knows (the initiator) — but it cannot know each message's N(S) or length. A row that checks against nothing held
 * is tried against that sender's control identities (8 N(S) x the lengths its position allows); where one checks, the
 * row opens that message as its header would have (to this radio, a Response owed), so an airing whose header was lost
 * still lands. HW 2026-12-09 (1a5eaef9, init=rx re-keys): two handover tries arrived with every row and no header and
 * the pairing failed PLAN/LOST; the first try of the runs that passed was lost the same way. A false match (~80
 * candidates x 2^-16 per stray row) opens a message that never completes; the CMAC judges any message that does.
 * Refreshed every service pass while the joiner waits (pair_wire.inc.c); it ages out CTLB_V2_HOLD_MS after the last. */
static uint32_t g_ctlb_peer_src, g_ctlb_peer_dst, g_ctlb_peer_t0;
static void ctlb_rx_expect_peer(uint32_t src, uint32_t dst, uint32_t now_ms)
{ g_ctlb_peer_src = src; g_ctlb_peer_dst = dst; g_ctlb_peer_t0 = now_ms; }
static int ctlb_v2_peer_young(uint32_t now_ms)
{
#ifdef CTLB_FAULT_V2_PEER_NEVER_AGES     /* R-C3: an expectation never ages out -> ctlbursthost t_v2_peer FAILS */
    (void)now_ms; return g_ctlb_peer_src != 0u;
#endif
    return g_ctlb_peer_src && (uint32_t)(now_ms - g_ctlb_peer_t0) < CTLB_V2_HOLD_MS;
}
/* #172: the PREAMBLES name the message that follows them. Each of a data over's 5 preamble CSBKs (stock's) carries its
 * sender, its addressee, group or individual, and how many bursts still follow — so a message whose header was lost is
 * still named, up to five times over. The sender gives the row CRC's identity; the count bounds the length (preamble i
 * says (CTLB_PREAMBLES - i) + CTLB_V2_BLOCKS(k) bursts follow, i unknown to the receiver); N(S) is tried over its 8
 * values, as for the expected peer. HW 2026-12-10/11 (d2b9128d, s_p111g / c171L): rx lost the header of one of each Send
 * to Net advert + chunk pair from tx at Low while that over's preambles and rows arrived — every row counted stray, and
 * the plan waited for the next send.
 * Two overs are kept, so a pump running behind (an advert and its chunk are back-to-back overs) still finds the over a
 * row came in: an over's preambles all arrive after the last over's rows, so a row's over is the newest whose last
 * preamble came before it. Written on the RX service thread (ctlb_rx_route77) and read on the console's (ctlb_pre_of),
 * each under the IRQ guard, so neither sees half a record. One copy and no first-preamble tick: RAM sits at the stack
 * floor (gd32f303_app.ld _min_msp_headroom; a second copy for the pump overran it by 24 B on 2026-12-11). */
#define CTLB_PRE_GAP_MS   500u    /* one over's preambles come ~60 ms apart: a longer gap is another over */
#define CTLB_PRE_SPAN_MS 1500u    /* last preamble -> last row: the header and k + 4 blocks at ~60 ms (<= 0.9 s), and slack */
typedef struct { uint32_t src, dst, t1; uint8_t tf_lo, tf_hi, group, pad; } ctlb_pre_ent;   /* t1: its last preamble */
typedef struct { ctlb_pre_ent e[2]; } ctlb_pre_rec;      /* e[0] the newest over's */
static ctlb_pre_rec g_ctlb_pre;
static void ctlb_pre_note(const uint8_t *c, unsigned len, uint32_t tk)
{
    ctlb_pre_ent *n = &g_ctlb_pre.e[0]; uint32_t dst, src; uint8_t tf, grp;
    if (len < CTLB_CSBK_LEN || !ctlb_preamble_parse(c, &dst, &src, &tf, &grp) || !(c[2] & 0x80u) || !src) return;  /* a DATA preamble */
#ifndef CTLB_FAULT_V2_PRE_NO_MERGE       /* R-C3: each preamble its own over -> the over a row came in is lost -> ctlbursthost t_v2_preamble FAILS */
    if (n->src == src && n->dst == dst && n->group == grp && tf < n->tf_lo && (uint32_t)(tk - n->t1) < CTLB_PRE_GAP_MS) {
        n->tf_lo = tf; n->t1 = tk; return; }   /* the same over's next preamble: one burst fewer to follow */
#endif
    g_ctlb_pre.e[1] = g_ctlb_pre.e[0];
    n->src = src; n->dst = dst; n->group = grp; n->tf_lo = n->tf_hi = tf; n->t1 = tk;
}
/* The over a row that arrived at `tb` came in, copied to *o: the newest whose last preamble came by then, if that was at
 * most CTLB_PRE_SPAN_MS before. 0 = none (no preamble heard, or a stale one). */
static int ctlb_pre_of(uint32_t tb, ctlb_pre_ent *o)
{
    int found = 0; unsigned i;
    const uint32_t pm = mon_irq_save();           /* the writer (ctlb_rx_route77) runs on the RX service thread */
    for (i = 0; i < 2u; i++) {
        const ctlb_pre_ent *e = &g_ctlb_pre.e[i];
        if (!e->src) continue;
#ifndef CTLB_FAULT_V2_PRE_NEWEST         /* R-C3: a later over's preambles name an earlier row -> ctlbursthost t_v2_preamble FAILS */
        if ((int32_t)(tb - e->t1) < 0) continue;               /* an over after this row */
#endif
#ifdef CTLB_FAULT_V2_PRE_ANY_AGE         /* R-C3: a stale over's preambles still name rows -> ctlbursthost t_v2_preamble FAILS */
        found = 1;
#else
        found = (uint32_t)(tb - e->t1) <= CTLB_PRE_SPAN_MS;
#endif
        if (found) *o = *e;
        break;
    }
    mon_irq_restore(pm);
    return found;
}
/* 1 when a k-row message fits what its over's preambles said is still to follow */
static int ctlb_pre_k_ok(const ctlb_pre_ent *e, unsigned k)
{
#ifdef CTLB_FAULT_V2_PRE_ANY_K           /* R-C3: the count is not used -> ctlbursthost t_v2_preamble FAILS */
    (void)e; (void)k; return 1;
#endif
    return CTLB_V2_BLOCKS(k) + 1u <= e->tf_lo && CTLB_V2_BLOCKS(k) + CTLB_PREAMBLES >= e->tf_hi;
}
/* 1 when row r checks as one of src's control messages: its N(S) and k returned. The ONE sender search — for the peer a
 * joiner waits on (pre = 0: any length its position allows) and for the sender an over's preambles named (pre: only the
 * lengths they allow). */
static int ctlb_v2_src_find(const uint8_t blk[CTLB_BLK_LEN], unsigned r, uint32_t src, const ctlb_pre_ent *pre,
                            uint8_t *ns, unsigned *k)
{
    const uint16_t c = (uint16_t)(((uint16_t)blk[2 + CTLB_BULK_UNIT] << 8) | blk[3 + CTLB_BULK_UNIT]);
    uint8_t p5[5]; unsigned kk, n;
    for (kk = 1u; kk <= CTLB_V2_MAXK; kk++) {
        if (r >= kk + CTLB_V2_NSYM(kk)) continue;            /* a position this length never airs */
        if (pre && !ctlb_pre_k_ok(pre, kk)) continue;        /* a length the preambles did not announce */
        for (n = 0u; n < 8u; n++)
            if (ctlb_row_crc(p5, ctlb_v2_pre(p5, src, (uint8_t)n, kk, r), blk + 2) == c) {
                *ns = (uint8_t)n; *k = kk; return 1; }
    }
    return 0;
}
/* the airing a row position belongs to: airing a carries positions a(k+3) .. a(k+3)+k+2 (ctlb_v2_row) */
static unsigned ctlb_v2_air_of(unsigned k, unsigned r) { return r / CTLB_V2_ROWS(k); }

/* One block: kept where its CRC checks — against the message in the slot, else the shelved (or expected) one, which
 * comes back into the slot when its row completes it — and its position is new. Returns 1 when the slot now holds k
 * rows (decode now). A row of the message just delivered from a LATER airing than any it was built from is a retry whose
 * header was lost (its sender missed the ACK): it opens that message again, so it is delivered again and answered. A row
 * matching nothing held, while a joiner waits on its peer, may open one of the peer's messages; else one of the sender
 * its over's preambles named (#172) — both by ctlb_v2_src_find. A damaged row, one of another message, a duplicate:
 * counted, dropped. */
static int ctlb_v2_rx_block(ctlb_v2_rx *s, const uint8_t blk[CTLB_BLK_LEN], uint32_t now_ms)
{
    const unsigned r = (blk[0] >> 1) & 0x7Fu;
    ctlb_v2_rx *sh = &g_ctlb_v2_shelf;
    if (r == CTLB_V2_TAIL_DBSN) { if (s->active) s->n_tail++; else s->n_late++; return 0; }
    if (s->active && ctlb_v2_row_ok(s, blk, r)) { s->t0 = now_ms; return ctlb_v2_keep(s, s, blk, r) == 2; }
#ifndef CTLB_FAULT_V2_NO_SHELF
    if (ctlb_v2_young(sh, now_ms) && ctlb_v2_row_ok(sh, blk, r)) {
        const int k = ctlb_v2_keep(sh, s, blk, r);
        sh->t0 = now_ms;
        if (k) s->n_shelf++;
        if (k == 2) { ctlb_v2_swap(s); s->n_swap++; return 1; }   /* complete on the shelf: into the slot, delivered */
        return 0;
    }
#endif
    if (!s->active && ctlb_v2_row_ok(s, blk, r)) {           /* the message just delivered */
        unsigned j, last = 0u;
        for (j = 0; j < s->held; j++) if (ctlb_v2_air_of(s->k, s->pos[j]) > last) last = ctlb_v2_air_of(s->k, s->pos[j]);
#ifndef CTLB_FAULT_V2_NO_AGAIN           /* R-C3: a header-less retry of it is only "late" -> ctlbursthost t_v2_again_nohdr FAILS */
        if (ctlb_v2_air_of(s->k, r) > last                  /* a later airing: a retry */
#ifdef CTLB_FAULT_V2_AGAIN_ANY_AIRING    /* R-C3: its own airing's parity rows reopen it -> ctlbursthost t_v2_again_nohdr FAILS */
            || 1
#endif
           ) {
            s->active = 1u; s->held = 0u; s->len = 0u; s->t0 = now_ms; s->how = CTLB_V2_AGAIN; s->n_again++;
            return ctlb_v2_keep(s, s, blk, r) == 2;
        }
#endif
        s->n_late++;                                        /* its parity rows, its own airing's */
        return 0;
    }
#ifndef CTLB_FAULT_V2_NO_PEER            /* R-C3: no peer search -> a header-less handover is never placed -> ctlbursthost t_v2_peer FAILS */
    if (ctlb_v2_peer_young(now_ms)) {
        uint8_t ns; unsigned k;
        if (ctlb_v2_src_find(blk, r, g_ctlb_peer_src, 0, &ns, &k)) {
            /* individual, a Response owed — as the ARQ's own header says (ctlb_v2_hdr_build) */
            ctlb_v2_rx_open(s, g_ctlb_peer_dst, g_ctlb_peer_src, k, ns, 0u, 1u, (uint8_t)(CTLB_SAP_V2 >> 4), now_ms);
#ifdef CTLB_FAULT_V2_PEER_GROUP          /* R-C3: opened as a group message (no ACK owed) -> ctlbursthost t_v2_peer FAILS */
            s->group = 1u;
#endif
            s->how = CTLB_V2_NOHDR; s->n_nohdr++;
            return ctlb_v2_keep(s, s, blk, r) == 2;
        }
    }
#endif
#ifndef CTLB_FAULT_V2_NO_PREAMBLE        /* R-C3: no preamble search -> a header-lost broadcast is never placed -> ctlbursthost t_v2_preamble FAILS */
    {   ctlb_pre_ent pe; uint8_t ns; unsigned k;
        if (ctlb_pre_of(now_ms, &pe) && ctlb_v2_src_find(blk, r, pe.src, &pe, &ns, &k)) {
            /* as its header would have opened it: the preambles' addressee and group bit (stock: preamble bit 6 == header
             * bit 7), A set as on every v2 control header — so an ACK is owed only for an individual message, as ever */
            ctlb_v2_rx_open(s, pe.dst, pe.src, k, ns, pe.group, 1u, (uint8_t)(CTLB_SAP_V2 >> 4), now_ms);
#ifdef CTLB_FAULT_V2_PRE_INDIVIDUAL      /* R-C3: a broadcast opened as individual (an ACK owed) -> ctlbursthost t_v2_preamble FAILS */
            s->group = 0u;
#endif
            s->how = CTLB_V2_PRE; s->n_pre++;
            return ctlb_v2_keep(s, s, blk, r) == 2;
        }
    }
#endif
    if (s->active) s->n_bad++;
    else s->n_stray++;
    return 0;
}
/* The joiner waiting for its CONFIRM knows the sender, the frame kind (its N(S)) and the length: the shelf takes that
 * identity (or keeps it young), so rows of an airing whose header was lost are placed by their CRC. Not over a young
 * pairing frame's rows held there. Called every service pass while it waits. */
static void ctlb_rx_expect(ctlb_v2_rx *s, uint32_t src, uint8_t ns, unsigned k, uint32_t now_ms)
{
    ctlb_v2_rx *sh = &g_ctlb_v2_shelf;
    if (k == 0u || k > CTLB_V2_MAXK) return;
    if (ctlb_v2_is(s, src, ns, k, now_ms)) { s->t0 = now_ms; return; }
    if (ctlb_v2_is(sh, src, ns, k, now_ms)) { sh->t0 = now_ms; return; }
#ifndef CTLB_FAULT_V2_NO_RANK
    if (ctlb_v2_young(sh, now_ms) && sh->held && (sh->ns & CTLB_NS_PAIR)) return;
#endif
    if (ctlb_v2_young(sh, now_ms) && sh->held) s->n_lost++;
    sh->src = src; sh->dst = 0u; sh->ns = ns; sh->k = (uint8_t)k; sh->group = 1u; sh->resp = 0u;
    sh->sap = (uint8_t)(((ns & CTLB_NS_PAIR) ? CTLB_SAP_V2P : CTLB_SAP_V2) >> 4);
    sh->len = 0u; sh->par = 0u; sh->held = 0u; sh->active = 1u; sh->t0 = now_ms;
    sh->how = CTLB_V2_NOHDR;                      /* opened by the expectation; its header, if heard, says BY_HDR */
}
/* A new pairing session: no part-built pairing frame of the last one (the slot's or the shelf's) may take its rows. */
static void ctlb_rx_drop_pair(ctlb_v2_rx *s)
{
    g_ctlb_peer_src = 0u;                         /* nor may the last session's peer expectation place them */
    if (s->active && (s->ns & CTLB_NS_PAIR)) { s->active = 0u; s->held = 0u; }
    if (g_ctlb_v2_shelf.active && (g_ctlb_v2_shelf.ns & CTLB_NS_PAIR)) { g_ctlb_v2_shelf.active = 0u; g_ctlb_v2_shelf.held = 0u; }
}
static const uint8_t *ctlb_v2_row_at(void *ctx, unsigned pos)
{
    const ctlb_v2_rx *s = (const ctlb_v2_rx *)ctx; unsigned j;
    for (j = 0; j < s->held; j++) if (s->pos[j] == pos) return s->row[j];
    return 0;
}
/* The k rows held -> the message's k*8 bytes in out (>= CTLB_V2_MAXK * 8). The identity is spent: a retry of it (its
 * sender missed the ACK) builds it again, and the replay window tells the duplicate. Returns the byte count, 0 when the
 * decode failed (counted). `rebuilt` counts the messages that needed a parity row. */
static unsigned ctlb_v2_rx_decode(ctlb_v2_rx *s, uint8_t *out)
{
    unsigned j, par = 0u;
    s->active = 0u; s->len = 0u;
    if (s->held < s->k || aesfh_rs_decode(s->k, CTLB_V2_NSYM(s->k), CTLB_BULK_UNIT, ctlb_v2_row_at, s, out,
                                          CTLB_BULK_UNIT) != 0) { s->n_fail++; return 0u; }
    for (j = 0; j < s->held; j++) if (s->pos[j] >= s->k) par = 1u;
    s->n_done++; s->n_rebuilt = (uint16_t)(s->n_rebuilt + par); s->par = (uint8_t)par;
    return (unsigned)s->k * CTLB_BULK_UNIT;
}

/* ── the transport's one receiver: the v2 slot. A message completes into its own row storage (`buf`, ctlb_rx_len
 * bytes), which stays put until the pump is called again — the pump stops at a completed message (ctl_burst_rx.inc.c). */
typedef ctlb_v2_rx ctlb_rx;
_Static_assert(CTLB_V2_MAXK * CTLB_BULK_UNIT == CTLB_RX_BUF, "a delivered message is CTLB_RX_BUF bytes at most");
static void ctlb_rx_init(ctlb_rx *r)
{
    unsigned char *p = (unsigned char *)r, *q = (unsigned char *)&g_ctlb_v2_shelf; unsigned i;
    for (i = 0; i < sizeof *r; i++) p[i] = 0u;
    for (i = 0; i < sizeof g_ctlb_v2_shelf; i++) q[i] = 0u;
}
static unsigned ctlb_rx_len(const ctlb_rx *r) { return r->len; }
static uint8_t  ctlb_rx_rebuilt(const ctlb_rx *r) { return r->par; }   /* the message delivered needed a parity row */
/* the k rows held -> the message, in place; 1 when it decoded (ctlb_rx_len bytes in r->buf) */
static int ctlb_rx_complete(ctlb_rx *r)
{
    uint8_t tmp[CTLB_RX_BUF]; unsigned n = ctlb_v2_rx_decode(r, tmp), i;
    if (!n) return 0;
    for (i = 0; i < n; i++) r->buf[i] = tmp[i];
    r->len = (uint8_t)n;
    return 1;
}

/* lc_pi.h — decoding the DMR link-control burst and its Privacy Indicator.
 *
 * The `0x77`/TYPE-`0x30` LC burst is the head of stock's whole decrypt chain, and wiring it up is a pure byte-offset
 * problem — exactly the kind no bench run can see. So the parse lives here, in one shared file, used by sct.inc.c
 * (lc77_note, the firmware) and lc_pi_test.c (`make lcpi`, host, no hardware): the self-check exercises the shipped
 * code, not a copy.
 *
 * ── Stock's chain ────────────────────────────────────────────────────────────────────────────
 * The reply parser, fid 0x77:
 *     param_1[0]=TYPE  [1]=fid  [2]=payload[0]=colour code  [3]=payload[1]  [4]=payload[2]  [5]=payload[3]=len
 *     guards: TYPE==0x30 · param_1[3]==0x43 · param_1[4] not in {0x20,0xA0} · MCU-side DMR mode == 2
 *     then:   copy param_1[5]+2 bytes from param_1+4 into the LC ring, and decode
 *   => the ring holds bytes from payload[2] onward.
 * The burst decoder takes the ring byte pbVar2[0] (= payload[2]) and switches on pbVar2[0] & 0xf; on case 0, and only
 * when bit 6 of pbVar2[0] is clear, it runs the PI parse if privacy is enabled. The PI parse, with p = pbVar2 + 2:
 *     alg = p[0] & 7            4 or 5 => AES; 1 and 2 are other classes
 *     key id = p[2]
 *     MI = p[3..6], 4 bytes
 *     if (the configured key id == key id) arm the decrypt, else block it
 *
 * ── The offsets, in this frame ─────────────────────────────────────────────────────────────────
 * `b` = payload[1] onward (a superset of stock's ring: it keeps the 0x43 marker), so stock's pbVar2 is b+1 and stock's
 * p is b+3:
 *     b[0] = 0x43        marker            (lc77_note's guard)
 *     b[1] = "FLCO" byte FLCO = b[1] & 0x0f, bit 6 must be clear
 *                        Note: "FLCO" here is stock's name for the burst data type (0 PI header, 1 voice LC header,
 *                        2 terminator, 6 data header). It is not the LC's FLCO: in a voice LC header the 9-byte LC is
 *                        b[3..11] (FLCO FID SVC dst src). Do not read b[1] as the LC's FLCO.
 *     b[2] = length      stock's burst is b[2]+2 bytes starting at b[1]
 *     b[3] = alg byte    alg = b[3] & 7
 *     b[5] = key ID
 *     b[6..9] = MI (4 bytes)
 *
 * Two independent cross-checks, both in the test:
 *  1. a real captured burst, `43 09 0c 1a 8a aa e2 ...`, gives FLCO 9 (not group voice, so no PI) and a stock burst
 *     length of 0x0c+2 = 14 from b[1], matching the recorded reading;
 *  2. this firmware's own TX PI burst (hw_build_pi_hdr, tx_sched.inc.c) is built from the same layout,
 *         f[0]=0x43  f[1]=0x00  f[2]=10  f[3]=alg (|0x20 on a private call)  f[4]=0x10  f[5]=keyid  f[6..9]=MI
 *     and lands on these offsets exactly: the TX builder and the RX parser agree by construction.
 * ============================================================================================ */
#ifndef LC_PI_H
#define LC_PI_H
#include <stdint.h>

/* Decoded state, per call: it is reset before each arm, because a key ID left over from a previous call would gate
 * this one. */
typedef struct {
    uint8_t  flco;        /* last FLCO seen (b[1] & 0x0f); 0xFF = none this call   */
    uint16_t flco_hist;   /* bitmask of every FLCO seen                            */
    uint32_t bursts;      /* FLCO-0 bursts that reached the PI parse               */
    uint32_t shorts;      /* FLCO-0 bursts too short to hold a PI                  */
    uint8_t  seen;        /* 1 = a valid AES PI was decoded                        */
    uint8_t  alg;         /* 4 = AES-128, 5 = AES-256                              */
    uint8_t  keyid;
    uint8_t  alg_other;   /* a non-AES alg we were told about; 0xFF = none         */
    uint8_t  mi[4];
} aesfh_lc_pi;

static inline void aesfh_lc_pi_reset(aesfh_lc_pi *s)
{
    s->flco = 0xFFu; s->flco_hist = 0; s->bursts = 0; s->shorts = 0;
    s->seen = 0; s->alg = 0; s->keyid = 0; s->alg_other = 0xFFu;
    for (int i = 0; i < 4; i++) s->mi[i] = 0;
}

/* `b` points at payload[1]; lc77_note has already checked b[0]==0x43 and the b[1] guards. */
static inline void aesfh_lc_pi_feed(aesfh_lc_pi *s, const uint8_t *b, int n)
{
    if (n < 2) return;
    const uint8_t flco_b = b[1];                  /* == stock's pbVar2[0] */
    s->flco = (uint8_t)(flco_b & 0x0Fu);
    s->flco_hist |= (uint16_t)(1u << s->flco);
    if (flco_b & 0x40u) return;                   /* stock runs case 0 only when bit 6 is clear */
    if (s->flco != 0u) return;                    /* only FLCO 0 (Group Voice) carries the PI */
    if (n < 10) { s->shorts++; return; }          /* need b[3] (alg) .. b[9] (MI end) */
    const uint8_t *p = b + 3;                     /* stock: p = pbVar2 + 2 */
    const uint8_t alg = (uint8_t)(p[0] & 7u);
    s->bursts++;
    if (alg != 4u && alg != 5u) { s->alg_other = alg; return; }
    s->seen = 1; s->alg = alg; s->keyid = p[2];
    for (int i = 0; i < 4; i++) s->mi[i] = p[3 + i];
}

/* Stock's timeslot filter, run on every LC burst before anything is decoded: a burst whose slot (bit 7 of pbVar2[0],
 * slot = bit + 1) differs from the slot locked to the call is discarded:
 *     accept if  locked == 0       (no slot locked to this call yet)
 *            or  slot == locked    (the call's slot)
 *     otherwise reject
 * Stock latches the slot when it decodes and applies a call's LC. DMR is two-slot TDMA, so this keeps the other slot's
 * traffic from driving the call being followed; on a single-slot bench every burst is slot 1 and it is inert.
 * One deliberate difference: stock clears the latch on a flag this firmware does not model; this clears it per listen,
 * with the rest of the per-listen census. */
static inline uint8_t aesfh_lc_slot(const uint8_t *b, int n)
{
    return (n < 2) ? 0u : (uint8_t)((b[1] >> 7) + 1u);   /* stock's slot number: 1 or 2 */
}

/* stock's accept/reject rule. `locked` is the call's slot (0 = none yet). */
static inline int aesfh_lc_slot_ok(uint8_t locked, uint8_t slot)
{
    return (locked == 0u) || (slot == locked);
}

/* Stock's voice-LC-header predicate, the trigger for the HPL unmute. Stock's burst decoder returns 2 (or 0x13 when bit 7
 * of pbVar2[4] is set) on case 1, and its event dispatcher unmutes on either. `b` points at payload[1], so b[1] is
 * stock's pbVar2[0] and b[3] its pbVar2[2]. All three parts, none optional:
 *   1. type nibble == 1                  -> case 1 entered
 *   2. bit 6 of pbVar2[0] clear
 *   3. (pbVar2[2] & 0x3f) outside 4..7   -> 4..7 are talker-alias blocks
 * On (3): stock tests pbVar2[2] raw and then masked, but the masked test is what guards the return. 4..7 are unchanged
 * by &0x3f, so a raw hit fails the masked test too, and a value like 0x44 that only aliases into 4..7 after masking is
 * caught by it as well. So this one masked test is stock's condition. It lives here, beside the offsets it depends on,
 * so `make lcpi` exercises the shipped predicate. */
static inline int aesfh_lc_is_voice_header(const uint8_t *b, int n)
{
    if (n < 4) return 0;                       /* need b[3] = stock's pbVar2[2] */
    if ((b[1] & 0x0Fu) != 0x01u) return 0;     /* 1. type nibble */
    if (b[1] & 0x40u) return 0;                /* 2. bit 6 must be CLEAR */
    { const uint8_t t = (uint8_t)(b[3] & 0x3Fu);
      if (t >= 4u && t <= 7u) return 0; }      /* 3. not a talker-alias block */
    return 1;
}

/* A call's START: its voice LC header (0x01) or its PI (0x00), the two bursts a call airs once, at its first visit.
 * Not the voice-header predicate alone: that also matches the embedded LC (0x11) every superframe of a running call
 * delivers (timeline `L01 L00 D L11 L1f`), so a call picked up mid-stream would read as a new one. On hardware (#200)
 * the returning call's own L11, 199 ms after its first delivery, did exactly that in 3 overs of 3. Bit 4 marks the
 * embedded LC (0x11, 0x1f); neither start burst has it. The PI test is the PI parser's (nibble 0, bit 6 clear), and
 * lc77_note's guards (b[0] == 0x43, not 0x20/0xA0) run before this as they do before the parser. */
static inline int aesfh_lc_is_call_start(const uint8_t *b, int n)
{
    if (n < 2 || (b[1] & 0x10u)) return 0;     /* bit 4: a running call's embedded LC */
    return aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u;
}

/* Stock's gate, as a predicate: decrypt is allowed unless a PI has named a different key. No PI yet => allowed, as
 * stock (its blocked flag starts at 0 and only a mismatch sets it). */
static inline int aesfh_lc_pi_key_ok(const aesfh_lc_pi *s, uint8_t our_keyid)
{
    return !s->seen || s->keyid == our_keyid;
}

#endif

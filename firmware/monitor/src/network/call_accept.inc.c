/* call_accept.inc.c — whose calls this radio opens for.
 *
 * TX addressing is dmr_build_lc() (radio_id.inc.c): a proper 9-byte LC — FLCO 0x00 Group / 0x03 Unit-to-Unit,
 * FID 0x10 + SVC 0x40 privacy when encrypted (both matched to the stock firmware's own air), DEST from g_dmr_tg, SRC
 * from g_dmr_id. On receive lc_pi.h decodes only the PI (alg/keyid/MI); this unit extracts DEST/SRC and compares them
 * to this radio's identity. Without it the radio would open for any decodable call, whoever it was addressed to: the
 * difference between "transmitting an address" and "being addressable".
 *
 * This is the receive-side decision, and nothing else: parse the 9 LC bytes, then decide. It does not
 * unmute, does not touch the SCT, and does not decide anything about decryption — a call it accepts
 * may still fail to decrypt, and that is a separate gate. */
#define MON_UNIT_CALLACC 1

#define CALL_TG_MAX      8u
#define CALL_FLCO_GROUP  0x00u   /* Group Voice        */
#define CALL_FLCO_UNIT   0x03u   /* Unit-to-Unit (private) */
#define CALL_FLCO_MASK   0x3Fu   /* byte0 bit7 is the ETSI Protect Flag, bit6 reserved — not the FLCO.
                                  * Stock leaves PF=0 (seen on its air, see dmr_build_lc), so a radio
                                  * that folded PF into the FLCO would misclassify anyone who set it. */
#define CALL_SVC_PRIVACY 0x40u   /* ServiceOptions bit6 — stock's privacy advertisement */

typedef struct { uint8_t flco, fid, svc, privacy; uint32_t dst, src; } call_lc;

typedef enum {
    CALL_REJECT = 0,        /* not for us */
    CALL_ACC_GROUP,         /* group call on a talkgroup we monitor */
    CALL_ACC_PRIVATE,       /* unit-to-unit addressed to our radio ID */
    CALL_ACC_MONITOR        /* accepted ONLY because promiscuous mode is on */
} call_verdict;

typedef struct {
    uint32_t my_id;              /* our 24-bit DMR id  */
    uint32_t tg[CALL_TG_MAX];    /* talkgroups we monitor */
    uint8_t  ntg;
    uint8_t  monitor;            /* promiscuous. Explicit, and off by default */
    uint32_t n[4];               /* per-verdict counters */
    uint32_t n_badflco;
} call_cfg;

static void call_cfg_init(call_cfg *c, uint32_t my_id)
{
    c->my_id = my_id & 0x00FFFFFFu; c->ntg = 0; c->monitor = 0; c->n_badflco = 0;
    for (unsigned i = 0; i < 4u; i++) c->n[i] = 0;
    for (unsigned i = 0; i < CALL_TG_MAX; i++) c->tg[i] = 0;
}

static int call_tg_add(call_cfg *c, uint32_t tg)
{
    tg &= 0x00FFFFFFu;
    for (unsigned i = 0; i < c->ntg; i++) if (c->tg[i] == tg) return 1;   /* idempotent */
    if (c->ntg >= CALL_TG_MAX) return 0;
    c->tg[c->ntg++] = tg; return 1;
}

/* Parse the 9-byte LC that dmr_build_lc() writes and stock transmits. Returns 1 on a well-formed
 * FLCO we understand, 0 otherwise (the caller should not act on *out then). */
static int call_lc_parse(const uint8_t *lc, call_lc *out)
{
    out->flco    = (uint8_t)(lc[0] & CALL_FLCO_MASK);
    out->fid     = lc[1];
    out->svc     = lc[2];
    out->privacy = (uint8_t)((lc[2] & CALL_SVC_PRIVACY) ? 1u : 0u);
    out->dst     = ((uint32_t)lc[3] << 16) | ((uint32_t)lc[4] << 8) | lc[5];
    out->src     = ((uint32_t)lc[6] << 16) | ((uint32_t)lc[7] << 8) | lc[8];
    return (out->flco == CALL_FLCO_GROUP || out->flco == CALL_FLCO_UNIT);
}

/* The LC inside an LC burst — the frame lc77_note() hands call_rx_lc(), off the air:
 *     43 01 09 | 00 10 40 | 00 00 09 | ss ss ss      (a call to TG 9, encrypted; ss = the talker's DMR ID)
 *     b[0] 0x43 marker · b[1] the burst's data type (low nibble: 0 PI header, 1 voice LC header, 2 terminator with LC,
 *     6 data header ...; bit 6 = stock's skip flag) · b[2] length · b[3..11] the 9-byte LC (FLCO FID SVC dst[3] src[3]).
 * lc_pi.h's offset table calls b[1] the "FLCO byte" — it is the data type; the LC's own FLCO is b[3] (stock's voice-header
 * predicate reads b[3] & 0x3f for the talker-alias FLCOs 4..7, lc_pi.h aesfh_lc_is_voice_header).
 * Do not parse the LC at b+1: that reads the data type as the FLCO and the length as the FID, so a PI header (type 0)
 * reads as a group call to 0x10f500 (REJECT), every voice header (type 1) as an unknown FLCO, and the addressed-call
 * verdict and the caller's name never see a real LC.
 * -> 1 an LC carried by this burst, parsed into *out · 0 not an LC-carrying burst (PI, data, CSBK, short) — not a bad LC
 *    · -1 an LC burst whose FLCO is not understood. Only the voice LC header and the terminator carry the LC (ETSI
 *    TS 102 361-1 §7.1); both arrive here (a terminator: `43 02 09 00 10 40 00 00 09 ss ss ss`). */
static int call_lc_from_burst(const uint8_t *b, int n, call_lc *out)
{
#ifndef CALL_FAULT_LC_AT_B1     /* R-C3: the LC parsed at b+1 — must fail callhost on the captured bursts */
    uint8_t t;
    if (n < 12) return 0;
    t = (uint8_t)(b[1] & 0x0Fu);
    if ((t != 0x01u && t != 0x02u) || (b[1] & 0x40u)) return 0;
    return call_lc_parse(b + 3, out) ? 1 : -1;
#else
    if (n < 10) return 0;
    return call_lc_parse(b + 1, out) ? 1 : -1;
#endif
}

/* The talker an LC burst names: the SRC of a voice LC header, the embedded LC of a voice superframe or the terminator,
 * parsed by call_lc_from_burst (a group or private call); 0 for every other burst (a PI, a data header, a talker alias,
 * an LC whose FLCO is not understood) and for SRC 0. It is the DMR ID an encrypted call's voice key is derived for
 * (voice_session.h, the talker): the receiver keys with exactly what the transmitter put in its LC. */
static uint32_t call_lc_talker(const uint8_t *b, int n)
{
    call_lc l;
    return call_lc_from_burst(b, n, &l) > 0 ? l.src : 0u;
}

/* The decision. Order matters: a genuine address match is reported as such even when promiscuous
 * mode is on, so `monitor` never disguises a call that was really for this radio. */
static call_verdict call_accept(call_cfg *c, const call_lc *l)
{
    call_verdict v;
    if (l->flco == CALL_FLCO_UNIT) {
        if (l->dst == c->my_id)      { v = CALL_ACC_PRIVATE; goto out; }
    } else if (l->flco == CALL_FLCO_GROUP) {
        for (unsigned i = 0; i < c->ntg; i++)
            if (l->dst == c->tg[i])  { v = CALL_ACC_GROUP;   goto out; }
    } else {
        c->n_badflco++; v = CALL_REJECT; goto out;           /* unknown FLCO: never guess */
    }
    v = c->monitor ? CALL_ACC_MONITOR : CALL_REJECT;
out:
    c->n[(unsigned)v]++;
    return v;
}

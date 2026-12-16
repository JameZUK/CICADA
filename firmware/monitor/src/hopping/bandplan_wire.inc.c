/* bandplan_wire.inc.c — the glue that carries the FH band plan between radios.
 *
 * crypto-core/control.[ch] carries the design: AESFH_CT_CFG_ADVERT (0x10), AESFH_CT_CFG_CHUNK (0x12),
 * aesfh_cfg_digest() and aesfh_cfg_accept() — versioned, anti-rollback, tamper-evident, and unit-tested. This unit
 * sends and receives them (bpw_rx_ctl in ctl_msg.inc.c's dispatch chain), carries mastership's grant, and runs the
 * pairing plan handover. Console thread: bpw_service owns all the keying; the RX handler never transmits.
 *
 * Why both radios advertise, and the newer one pushes. There is no CFG_REQUEST type, and none is
 * needed: every radio periodically advertises {version, digest}, and a radio hearing an advert older
 * than its own plan sends the chunks. That is symmetric — no roles in the transport, no request that
 * can be lost, and it converges from either direction. Mastership decides who may edit (mastership.
 * inc.c); it deliberately does not decide who may transmit an advert, because a slave that has been
 * out of range needs its adverts heard in order to be caught up.
 *
 * The advert is the mismatch detector, and that is its main job. It is cheap enough to send often
 * and carries the digest, so a radio can learn "your plan is not my plan" without transferring
 * anything. Two radios on different hopsets hop differently and never meet; the only symptom is a
 * dead link. g_bpw_mismatch is what puts that on the screen instead.
 *
 * Warning: same version, different digest is the case that must never be silently ignored. It should be
 * impossible — the version bumps on every edit — so if it happens, something is wrong that the
 * anti-rollback cannot fix by itself (a cloned radio, a version counter reset by a flash wipe). It is
 * not auto-resolved: neither side can tell which plan is right, and picking one at random would
 * make a real divergence look like it healed. It is flagged and left for the user. */

#define BPW_BLOB_MAX  (4u + 1u + BP_MAX_RANGES * 10u) /* bp_blob: the channel net, then bp_serialise_of's 10 B per enabled range */
#define BPW_CHUNK_MAX 48u                        /* payload = 7 B header + data; stays inside pay[64] */
/* The pairing handover is one pass into the ARQ: the advert takes the slot under ARQ and every chunk must fit the
 * queue behind it (ctlb_send_arq_upto refuses a full queue, and the handover then reads "failed"). Today 80 B ->
 * 2 chunks -> 2 queue slots: exactly full. Growing the plan or shrinking the queue must fail here. */
/* the plan blob is always one the config digest authenticates whole (aesfh_cfg_accept refuses longer) */
_Static_assert(BPW_BLOB_MAX <= AESFH_CFG_BLOB_MAX, "the plan blob outgrew what aesfh_cfg_digest authenticates");
_Static_assert((BPW_BLOB_MAX + BPW_CHUNK_MAX - 1u) / BPW_CHUNK_MAX <= CTLB_ARQ_QN,
               "the pairing plan handover's chunks no longer fit the ARQ queue behind its advert");

static uint8_t  g_bpw_blob[BPW_BLOB_MAX];        /* reassembly buffer                          */
static uint8_t  g_bpw_have;                      /* bytes contiguously received                */
static uint8_t  g_bpw_total;                     /* expected blob length                       */
static uint32_t g_bpw_ver;                       /* version the in-flight blob belongs to      */
static uint8_t  g_bpw_dig[8];                    /* digest advertised with it                  */
static uint32_t g_bpw_ours;                      /* this radio's version as compared in that same advert —
                                                  * part of the same snapshot, see the accept check */
static uint8_t  g_bpw_mismatch;                  /* a peer disagrees — shown on the screen     */
static uint32_t g_bpw_adv_tx, g_bpw_adv_rx, g_bpw_chunk_tx, g_bpw_chunk_rx;
static uint32_t g_bpw_applied, g_bpw_rejected;
static uint32_t g_bpw_named;                     /* chunks that named their own blob, no advert having named it (#175) */
static uint32_t g_bpw_adv_seen_ver, g_bpw_adv_seen_dig;   /* the last advert judged for this net: version + 32 bits of its
                                                             * digest, so its own chunk does not run the handler twice (#175) */
static uint32_t g_bpw_othernet;                  /* adverts / plans for another channel net: not ours to judge */
/* the channel net on the wire, little-endian (the wire's own: this unit does not lean on the NAND store's helpers) */
static uint32_t bpw_le32(const uint8_t *p){ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
/* Grant/reclaim handover state. Declared here (with the counters) because bpw_send_grant/bpw_rx
 * use it before the g_bpw_pair_* block below. Mirrors g_bpw_pair_* — bpw_service owns all the keying. */
#define BPW_GRANT_TRIES   3u
static uint8_t  g_bpw_grant_due  = 0;   /* `plan grant`: send CFG_GRANT this many more times */
static uint16_t g_bpw_grant_to   = 0;   /* the successor id being granted */
static uint32_t g_bpw_grant_refused;      /* grants to this radio refused as stale */
static uint32_t g_bpw_grant_noplan;       /* grants to this radio refused: no plan on its channel to assert with (#118) */
static uint16_t g_bpw_grant_term = 0;   /* the term the successor should adopt (g_ms.term+1 at grant time) */
static uint8_t  g_bpw_adv_due    = 0;   /* this radio became master (grant received, or reclaim): assert via advert */
static uint32_t g_bpw_grant_tx = 0, g_bpw_grant_rx = 0, g_bpw_reclaim = 0;

/* Automatic advertising — user-enabled, and the user is notified every time it keys.
 *
 * Note: an advert is a transmission, so this is opt-in and it announces itself. Two separate things,
 * because either alone is not enough: the setting means the radio never keys unprompted out of the
 * box, and the notice means a user who forgot enabling it finds out from the radio rather
 * than from a spectrum analyser. Default off, like every other feature that transmits.
 *
 * The interval is deliberately long. An advert is 13 payload bytes and its job is convergence,
 * not liveness — two radios that are both on will agree within one interval, and one that has been
 * away converges when it next hears or is heard. A short interval would buy nothing and would make
 * the notification into noise, which is how a notification stops being read. */
#define BPW_ADVERT_MS 120000u

static uint8_t  g_bpw_auto = 0;          /* the setting: 0 = never keys for config sync */
static uint8_t  g_bpw_push_due = 0;      /* a peer advertised older: push, from the service context */
static uint8_t  g_bpw_net_due = 0;       /* the menu's Send to Net: advert + chunks to the group, from the service */
static uint32_t g_bpw_push_to  = 0;      /* that peer's DMR id (the advert's source); 0 = unknown -> group */
static uint32_t g_bpw_next_ms = 0;
static uint8_t  g_bpw_armed = 0;         /* the first service call arms the deadline, never fires */

/* to == 0: the group send (broadcast, unacknowledged — stock gives a group send no retry).
 * to != 0: individual to that DMR id under stock's confirmed-data ARQ: ACKed, resent every 7.5 s up
 * to 5 attempts, and in order behind any message already under ARQ — so an advert then its chunks arrive
 * advert-first, which the joiner's chunk handler requires. */
/* the power policy for the next individual sends: the pairing handover sets CTLB_UPTO_PAIR around its own sends
 * (the pairing ladder below Very Low — the radios are side by side), everything else uses the normal ramp. */
static uint8_t g_bpw_upto = CTLB_UPTO_POLICY;
/* the plan being received is a pairing handover the joiner adopts regardless of its own version, and the master
 * id its advert named (applied when the chunks complete) */
static uint8_t  g_bpw_pair_adopt;
/* The pairing handover's plan was refused here. Sticky until the next advert re-arms a blob: every chunk while set is
 * withheld. An ARQ resend is byte-identical (same counter), so ctlm_open refuses it as a replay upstream, and a replay
 * is authentic, so it would owe the ACK there: ctlm_deliver asks bpw_pair_withholds() before ACKing a replayed CFG_*
 * message, and the flag covers both paths. */
static uint8_t  g_bpw_pair_refused;
static uint16_t g_bpw_adopt_master;
static uint16_t g_bpw_adopt_term;   /* the advertiser's mastership term, adopted with its plan (the plan's term is the channel's) */
static uint32_t g_bpw_adopt_net;    /* the advertiser's channel net (its advert's pay[15..18]): where a pairing files the plan */
static uint32_t g_bpw_filed_other;  /* pairing plans filed on another channel than the one in use (#114; `plan sync` prints it) */
static int chan_slot_for_net(uint32_t net, int prefer);   /* channels.inc.c (later) */
/* #114: a pairing's plan for another channel than the one in use, held until the pairing is decided — committed with the
 * key (pair_decide -> bpw_filed_commit), dropped by an undo (bpw_pair_restore); filed at once when nothing is pending */
static struct { bandplan_t bp; uint16_t term, seq; int16_t slot; uint8_t held; } g_bpw_filed;
static int bpw_filed_commit(void)
{
    if (!g_bpw_filed.held) return 1;
    g_bpw_filed.held = 0u;
    if (!bpc_put(g_bpw_filed.slot, &g_bpw_filed.bp, g_bpw_filed.term, g_bpw_filed.seq) || !bps_write_ms(g_ms.term, g_ms.is_master)) {
        g_bps_savefail++; return 0; }
    g_bps_saves++;
    return 1;
}
/* The pairing's deferred plan save, at its confirm (pair_decide): the plan held for another channel when there is one —
 * the channel in use then hops what it did, and a bandplan_save() of it would only turn its base copy into an own record
 * — else the channel in use's, as before. 1 = saved. */
static int bpw_pair_plan_commit(void) { return g_bpw_filed.held ? bpw_filed_commit() : bandplan_save(); }
/* The channel net a plan is FOR: hop_net() with the channel's own colour code. Outside a pairing the two are one; while a
 * pairing has taken the radio its Cc is the exchange's (pair_take_apply, PAIR_TAKE_CC), so the advert names the user's
 * channel by this and a joiner files the plan on its channel of that frequency and colour code (#114). */
static uint32_t bpw_chan_net(void)
{
#ifndef BPW_FAULT_NET_TAKE_CC       /* R-C3: bpwrxhost t_join_files_by_net FAILS (the advert names the pairing's Cc) */
    return (g_chan_khz << 4) | (uint32_t)pair_keep_cc();
#else
    return hop_net();
#endif
}
static int  bpw_send_to(uint8_t *msg, size_t mlen, uint32_t to)
{
    if (!mlen) return 0;
    if (to) return ctlb_send_arq_upto(msg, (unsigned)mlen, to, g_bpw_upto) ? 1 : 0;
    return ctlb_tx_message(msg, (unsigned)mlen, g_dmr_tg, g_dmr_id, 1) ? 1 : 0;
}
static int  bpw_send(uint8_t *msg, size_t mlen) { return bpw_send_to(msg, mlen, 0u); }
/* A plan chunk. To one peer, as any individual send (ARQ: resent until ACKed). To the net, aired twice (#176): a group send
 * is unacknowledged, and a member that missed the chunk is left on the old plan until the next Send to Net (bench,
 * 2026-12-11/12: a member lost the chunk in 11 of 61 sends). The second airing is the first's message under
 * its N(S) with fresh repair rows (ctlb_tx_message_twice), so a member completes from the two airings together; one that
 * applied the first seldom hears the second out (it re-lands). The advert airs once: the first chunk says it (#175). */
static int  bpw_send_chunk(uint8_t *msg, size_t mlen, uint32_t to)
{
#ifndef BPW_FAULT_CHUNK_ONCE              /* R-C3: a group chunk aired once -> bpwrxhost t_chunk_aired_twice FAILS */
    if (!to && mlen) return ctlb_tx_message_twice(msg, (unsigned)mlen, g_dmr_tg, g_dmr_id, 1) ? 1 : 0;
#endif
    return bpw_send_to(msg, mlen, to);
}

/* ---- the net's member registry, in pages (net_reg.inc.c) ----------------------------------------------------------
 * The registry travels with mastership: the master sends it to the group after a join and in front of every grant, and
 * every member merges what it hears (nreg_rx_page). A page is a registry of up to NREG_PAGE_N members with the whole
 * registry's next: self-contained, merged as it comes, in any order, so a lost page costs only its members until the
 * next send. Group sends: unacknowledged, like the plan's (stock gives a group send no retry). */
_Static_assert(AESFH_REG_SER_LEN(NREG_PAGE_N) + AESFH_CTRL_HDR + AESFH_CTRL_TAG <= CTLB_MAX_MSG,
               "a registry page must fit one control message on the transport");
static uint32_t g_bpw_reg_tx_fail;
/* Every page, to the group (to = 0) or to one radio under the ARQ (a joiner, #155). 1 = every page sent / queued. */
static int bpw_reg_send_to(uint32_t to)
{
    uint8_t pay[AESFH_REG_SER_LEN(NREG_PAGE_N)], msg[AESFH_CTRL_MAX];
    unsigned pg, n, sent = 0u;
    for (pg = 0u; (n = nreg_page(pay, sizeof pay, pg)) != 0u; pg++) {
        if (!ctlm_enc_ready()) { g_bpw_reg_tx_fail++; return 0; }   /* encrypted, like every CFG_*: a set clock */
        size_t mlen = aesfh_ctrl_build(msg, ckey(), AESFH_CT_CFG_REG, g_my_idx, ctl_next_seq(), pay, (uint8_t)n, 1);
        if (!bpw_send_to(msg, mlen, to)) { g_bpw_reg_tx_fail++; return 0; }
        if (to) g_nreg_pg_txj++; else g_nreg_pg_tx++;
        sent++;
    }
    return sent != 0u;
}
static int bpw_reg_send(void) { return bpw_reg_send_to(0u); }

/* ---- deserialise: the exact inverse of bp_serialise_of() -----------------------------------------
 * Note: validated, not trusted. These bytes came off the air. Even authenticated, they were produced by
 * another build which may have had different band windows, so every range goes through the same
 * bp_range_check() the console and the flash loader use. A plan that is half a peer's is exactly the
 * divergence this feature exists to prevent, so a bad range rejects the whole blob. */
static int bpw_deserialise(const uint8_t *b, unsigned n, bandplan_t *out)
{
    /* A plan belongs to a channel net (bp_blob: the net is the first 4 bytes the digest covers). Another channel's
     * plan is refused whole — on a chance hop overlap it would otherwise land in the wrong channel.
     * A pairing handover is the one exception (g_bpw_pair_adopt): the joiner is enrolled into the initiator's net, on
     * the pairing's own channel, so it takes the plan into the channel it has selected whatever that channel's net. */
#ifndef BPW_FAULT_NET_UNCHECKED     /* R-C3: bpwrxhost t_other_net FAILS (another channel's plan adopted) */
    if (n < 4u || (!g_bpw_pair_adopt && bpw_le32(b) != hop_net())) { g_bpw_othernet++; return 0; }
#else
    if (n < 4u) return 0;
#endif
    b += 4; n -= 4u;
    uint8_t fl = 0u;
    if (n % 10u == 1u) {                         /* a flags byte first (bp_serialise_of): only a known, non-zero one */
        fl = b[0];
        if (!fl || (fl & (uint8_t)~BP_F_KNOWN)) return 0;
        b += 1; n -= 1u;
    }
    if (n % 10u || n / 10u > BP_MAX_RANGES) return 0;
    bandplan_t cand; unsigned i, k = n / 10u;
    for (i = 0; i < BP_MAX_RANGES; i++){ cand.r[i].base_kHz = 0; cand.r[i].step_Hz = 0;
                                         cand.r[i].count = 0; cand.r[i].on = 0; cand.r[i]._pad = 0; }
    cand.n = (uint8_t)k; cand.flags = 0u;
#ifndef BPW_FAULT_FLAGS_DROPPED   /* R-C3: bpwrxhost t_flags_carried FAILS (a Per-Over plan arrives Live) */
    cand.flags = fl;
#endif
    for (i = 0; i < k; i++){
        const uint8_t *p = b + i * 10u;
        cand.r[i].base_kHz = (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
        cand.r[i].step_Hz  = (uint32_t)p[4] | ((uint32_t)p[5]<<8) | ((uint32_t)p[6]<<16) | ((uint32_t)p[7]<<24);
        cand.r[i].count    = (uint16_t)((uint16_t)p[8] | ((uint16_t)p[9]<<8));
        cand.r[i].on       = 1u;                 /* the blob carries only enabled ranges, by design */
        if (bp_range_check(&cand.r[i]) != BP_OK) return 0;
    }
    *out = cand;
    return 1;
}

/* ---- advertise {version, digest} -------------------------------------------------------------- */
/* The advert's 21-byte payload: {version 4, digest 8, blob length 1, master 2, channel net 4, mastership term 2}. ONE
 * builder: the advert sends it whole, and a group push's first chunk carries its announcing part (#175, below). */
#define BPW_ADV_LEN 21u
static void bpw_advert_pay(uint8_t pay[BPW_ADV_LEN], uint32_t ver, const uint8_t dig[8], uint8_t bn)
{
    pay[0]=(uint8_t)ver; pay[1]=(uint8_t)(ver>>8); pay[2]=(uint8_t)(ver>>16); pay[3]=(uint8_t)(ver>>24);
    for (int i = 0; i < 8; i++) pay[4+i] = dig[i];
    pay[12] = bn;
    /* Who this radio believes is master travels with the advert, not with the plan. That gives
     * ms_on_advert() its wire — the term rules stay in one place (mastership.inc.c) instead of being
     * re-implemented here — and it is the advert, not the config blob, that mastership is about. */
    pay[13] = (uint8_t)g_ms.master_id; pay[14] = (uint8_t)(g_ms.master_id >> 8);
    /* The channel net the plan is for, and mastership's term. The version above is the selected channel's plan's
     * (per channel), so mastership's term travels separately for ms_on_advert. */
    { const uint32_t net = bpw_chan_net(); pay[15] = (uint8_t)net; pay[16] = (uint8_t)(net >> 8); pay[17] = (uint8_t)(net >> 16); pay[18] = (uint8_t)(net >> 24); }
    pay[19] = (uint8_t)g_ms.term; pay[20] = (uint8_t)(g_ms.term >> 8);
}
/* Of a given plan and version: the live plan under its own version (bpw_advert_to), or a master's draft under the version
 * its Send to Net will save it with (bpw_service, #111) — one builder, so what is announced and what is stored agree. */
static int bpw_advert_of(uint32_t to, const bandplan_t *p, uint32_t ver)
{
    if (!ctlm_enc_ready()) return 0;             /* encrypted CFG_* — needs a set clock */
    uint8_t blob[BPW_BLOB_MAX], pay[BPW_ADV_LEN], msg[AESFH_CTRL_MAX];
    uint32_t bn = bp_blob_of(p, blob, sizeof blob);
    uint8_t dig[8]; aesfh_cfg_digest(dig, ckey(), ver, blob, bn);
    bpw_advert_pay(pay, ver, dig, (uint8_t)bn);
    size_t mlen = aesfh_ctrl_build(msg, ckey(), AESFH_CT_CFG_ADVERT, g_my_idx, ctl_next_seq(),
                                   pay, sizeof pay, 1);
    /* mirror the advert built into `ctl`'s txbuf (the last-built-message mirror), so a joiner's CMAC-refused rejbuf
     * can be diffed against exactly what was signed. */
    { unsigned i; for (i = 0; i < mlen && i < CTLB_MAX_MSG; i++) g_ctlm_txbuf[i] = msg[i];
      g_ctlm_txlen = (uint8_t)(mlen < CTLB_MAX_MSG ? mlen : CTLB_MAX_MSG); }
    if (!bpw_send_to(msg, mlen, to)) return 0;
    g_bpw_adv_tx++; return 1;
}
static int bpw_advert_to(uint32_t to) { return bpw_advert_of(to, &g_bp, bp_version()); }   /* the live plan, the one hopped */
static int bpw_advert(void) { return bpw_advert_to(0u); }   /* the group advert (periodic, `plan advert`) */

/* emit a CFG_GRANT to the net: {to_id, new_term}. The named successor's ms_on_grant adopts it. */
static int bpw_send_grant(uint16_t to_id, uint16_t new_term)
{
    if (!ctlm_enc_ready()) return 0;             /* encrypted CFG_* — needs a set clock */
    uint8_t pay[4], msg[AESFH_CTRL_MAX];
    pay[0]=(uint8_t)to_id;    pay[1]=(uint8_t)(to_id>>8);
    pay[2]=(uint8_t)new_term; pay[3]=(uint8_t)(new_term>>8);
    size_t mlen = aesfh_ctrl_build(msg, ckey(), AESFH_CT_CFG_GRANT, g_my_idx, ctl_next_seq(), pay, sizeof pay, 1);
    if (!bpw_send(msg, mlen)) return 0;
    g_bpw_grant_tx++; return 1;
}
/* arm a grant to <to_id> (`plan grant`, after ms_grant set ho_pending). bpw_service owns the keying,
 * exactly as it does for the pairing handover — the console never TXes the grant itself. new_term is the
 * master's term+1: the term the successor adopts and then asserts, which demotes the old master. */
static void bpw_grant_arm(uint16_t to_id)
{
    g_bpw_grant_to = to_id; g_bpw_grant_term = (uint16_t)(ms_term_seen(&g_ms) + 1u);   /* above every term heard */
    g_bpw_grant_due = BPW_GRANT_TRIES;
}

/* ---- push the blob as chunks, to a peer whose advert was older -------------------------------- */
/* #175: a group push's FIRST chunk also carries what its advert announced — the advert payload's digest, master, channel
 * net and mastership term (BPW_ADV_LEN less the version and length the chunk header already holds) — after its data. A
 * group send is unacknowledged and nothing re-airs a lost advert (automatic advertising ships off), and a receiver takes
 * chunks only for a blob an advert named: on the bench, 5 of 10 first-send misses at Auto were a receiver that lost the
 * advert's over and threw away the chunk it had whole (21 plannet runs, 2026-12-10/11). The chunk is authenticated like
 * the advert (same sender, same key, same instant), so a receiver with no advert runs the advert's own handler from it.
 * Only the group push: an individual push (a peer's older advert, the pairing handover) airs under ARQ, advert first and
 * resent until ACKed, so its chunks stay byte-identical. Old builds read n data bytes and ignore what follows. The first
 * chunk holds BPW_ANNOUNCE_LEN less data, so its payload stays within the largest chunk's (7 + BPW_CHUNK_MAX). */
#define BPW_ANNOUNCE_LEN (BPW_ADV_LEN - 5u)      /* 16 B: digest 8, master 2, channel net 4, term 2 */
_Static_assert(BPW_ANNOUNCE_LEN < BPW_CHUNK_MAX, "a group push's first chunk would carry no plan data");
/* the advert payload <-> a chunk's announcement: the same 16 bytes, in the advert's order, without version and length */
static void bpw_announce_of(uint8_t out[BPW_ANNOUNCE_LEN], const uint8_t adv[BPW_ADV_LEN])
{
    for (unsigned i = 0; i < 8u; i++) out[i] = adv[4u + i];            /* digest */
    for (unsigned i = 0; i < 8u; i++) out[8u + i] = adv[13u + i];      /* master, net, term */
}
static void bpw_advert_from(uint8_t adv[BPW_ADV_LEN], const uint8_t *ver4, uint8_t total, const uint8_t ann[BPW_ANNOUNCE_LEN])
{
    for (unsigned i = 0; i < 4u; i++) adv[i] = ver4[i];
    for (unsigned i = 0; i < 8u; i++) adv[4u + i] = ann[i];
    adv[12] = total;
    for (unsigned i = 0; i < 8u; i++) adv[13u + i] = ann[8u + i];
}
/* Of a given plan and version, as bpw_advert_of (the advert in front of these chunks names the same blob). */
static int bpw_push_of(uint32_t to, const bandplan_t *p, uint32_t ver)
{
    /* the index is latched for the whole push and re-judged per chunk (the ARQ airings take seconds, and a console
     * `call me <idx>` between them would seal the remaining chunks off the role) */
    const uint16_t idx = g_my_idx;
    if (!ctlm_enc_ready_idx(idx)) return 0;      /* encrypted CFG_* — needs a set clock */
    uint8_t blob[BPW_BLOB_MAX], pay[7 + BPW_CHUNK_MAX], msg[AESFH_CTRL_MAX];
    uint32_t bn = bp_blob_of(p, blob, sizeof blob), off = 0;
    uint8_t dig[8]; aesfh_cfg_digest(dig, ckey(), ver, blob, bn);
    uint8_t ann[BPW_ANNOUNCE_LEN];
    { uint8_t adv[BPW_ADV_LEN]; bpw_advert_pay(adv, ver, dig, (uint8_t)bn); bpw_announce_of(ann, adv); }
    while (off < bn) {
        /* ctlm_enc_ready() above is one check for several mints. The counter saturates at 0xFFFFFFFF (a clock read past
         * 2^31 s), so a push that reached it mid-loop would seal every later chunk on the same counter: one CTR block
         * reused across chunks. Each mint is re-checked: the saturated value goes out at most once. */
#ifndef BPW_FAULT_PUSH_ONE_CHECK
        if (ctl_seq_exhausted()) return 0;
#endif
#ifndef BPW_FAULT_PUSH_IDX_DRIFT     /* R-C3 */
        if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;
#endif
#ifndef BPW_FAULT_NAMED_ON_ARQ           /* R-C3: bpwrxhost t_chunk_names_its_plan FAILS (an ARQ push's chunks change) */
        const uint32_t named = (to == 0u && off == 0u) ? BPW_ANNOUNCE_LEN : 0u;
#else
        const uint32_t named = (off == 0u) ? BPW_ANNOUNCE_LEN : 0u;
#endif
        uint32_t n = bn - off; if (n > BPW_CHUNK_MAX - named) n = BPW_CHUNK_MAX - named;
        pay[0]=(uint8_t)ver; pay[1]=(uint8_t)(ver>>8); pay[2]=(uint8_t)(ver>>16); pay[3]=(uint8_t)(ver>>24);
        pay[4]=(uint8_t)off; pay[5]=(uint8_t)bn; pay[6]=(uint8_t)n;
        for (uint32_t i = 0; i < n; i++) pay[7+i] = blob[off+i];
        for (uint32_t i = 0; i < named; i++) pay[7+n+i] = ann[i];
        size_t mlen = aesfh_ctrl_build(msg, ckey(), AESFH_CT_CFG_CHUNK, idx, ctl_next_seq(),
                                       pay, (uint8_t)(7u + n + named), 1);
        if (!bpw_send_chunk(msg, mlen, to)) return 0;
        g_bpw_chunk_tx++; off += n;
    }
    return 1;
}
static int bpw_push_to(uint32_t to) { return bpw_push_of(to, &g_bp, bp_version()); }   /* the live plan */

/* A pairing handover this radio refused — its ACK is taken back. The initiator commits the pairing on the handover's
 * ACKs (bpw_pair_handover_state), so an ACK means "adopted", not only "authentic": a plan this build will not take
 * (another build's range, a bad digest) must not be ACKed, or the initiator saves the new key as master while this
 * joiner times out and undoes — two radios on different keys that can no longer reach each other to fix it. Withheld:
 * the initiator's ARQ gives up (PWZF_PLAN) and undoes, and this side fails at once (pair_plan_refused). Ordinary plan
 * sync is untouched: a refused stale/foreign plan there is still a fine "got it, no thanks". */
/* asked by ctlm_deliver for a replayed message (an ARQ resend) before it owes the ACK: a refused handover's resend
 * must not be ACKed either, or the initiator commits on it. */
static int bpw_pair_withholds(uint8_t type)
{
#ifdef BPW_FAULT_REPLAY_ACKED            /* R-C3: a refused handover's resend is ACKed -> bpwrxhost/ctlmsghost FAIL */
    (void)type; return 0;
#else
    return g_bpw_pair_refused && (type == AESFH_CT_CFG_CHUNK || type == AESFH_CT_CFG_ADVERT);
#endif
}
/* the refusal is scoped to its pairing: pair_stop_all clears it, so a later non-pairing ARQ resend (an ordinary plan
 * push) is not left un-ACKed until "any advert" happens to arrive. */
static void bpw_pair_refused_clear(void) { g_bpw_pair_refused = 0u; }
static void bpw_pair_refuse(void)
{
    if (!g_bpw_pair_adopt) return;
    g_bpw_pair_refused = 1u;
#ifndef BPW_FAULT_REFUSAL_ACKED           /* R-C3: the refused plan's ACK still goes out -> check_bandplan_wire FAILS */
    ctlb_resp_refuse();
#endif
    pair_plan_refused();
}

/* #119: a step-down is saved when it happens, not when the new master's plan lands. Until 2026-12-03 only the plan's
 * adoption saved it, so a demoted master whose plan transfer was still open — a reboot, the bench teardown's `plan load
 * stored` — came back master at its old term (bench, 2026-12-03) and could invite beside the real master. The term is saved
 * as held: the advert's raise is undone (the term arrives with its plan), and a slave at its old term follows the next
 * advert it hears. A pairing awaiting its answer persists nothing (bandplan_save's rule; pair_decide saves the outcome). */
static void bpw_ms_persist(void)
{
    if (g_pend.pending) return;
    if (bps_write_ms(g_ms.term, g_ms.is_master)) g_bps_saves++;
    else { g_bps_savefail++; ui_notify(UI_WARN, "FH STEP-DOWN NOT SAVED"); }
}

/* An advert's payload (BPW_ADV_LEN bytes) from the sender of the message being handled (g_ctlb_rx.src): mastership, then
 * the blob this radio should expect. ONE handler: a CFG_ADVERT runs it, and so does a group push's first chunk that names
 * its own blob when no advert named it here (#175). */
static void bpw_on_advert(const uint8_t *pay)
{
    uint32_t theirs = (uint32_t)pay[0] | ((uint32_t)pay[1]<<8) | ((uint32_t)pay[2]<<16) | ((uint32_t)pay[3]<<24);
    uint32_t ours   = bp_version();
    /* Another channel's advert is not this radio's to judge — its plan is another channel's (a chance overlap of two
     * hopping nets): no mismatch, no push, no mastership from it. A per-channel key would not even open it. */
    const uint8_t joining = pair_joining_from(g_ctlb_rx.src) ? 1u : 0u;   /* (below): the pairing peer's net is ours */
#ifdef BPW_FAULT_SEEN_BEFORE_NET         /* R-C3: bpwrxhost t_chunk_names_its_plan FAILS (another net's advert suppresses) */
    g_bpw_adv_seen_ver = theirs; g_bpw_adv_seen_dig = bpw_le32(pay + 4);
#endif
#ifndef BPW_FAULT_NET_UNCHECKED
    if (!joining && bpw_le32(pay + 15) != bpw_chan_net()) { g_bpw_othernet++; return; }
#endif
    /* judged for this net from here on: recorded only past the net check, as two nets' versions (a term and a count) can
     * well be equal, and another net's advert must not stand in for this net's lost one (#175) */
    g_bpw_adv_seen_ver = theirs; g_bpw_adv_seen_dig = bpw_le32(pay + 4);
    const uint16_t their_ms = (uint16_t)((uint16_t)pay[19] | ((uint16_t)pay[20] << 8));
    /* Mastership first, and through the FSM. ms_on_advert() owns "higher term wins", the
     * same-term tiebreak and the step-down — none of it is re-decided here.
     * Note: this can change this radio's term, which changes bp_version(), so `ours` was read before it. The
     * comparison below must use the version this radio advertised, not one this call just moved. */
    const uint16_t term0 = g_ms.term;
    const int msr = ms_on_advert(&g_ms, their_ms,
                                 (uint16_t)((uint16_t)pay[13] | ((uint16_t)pay[14] << 8)), 0);
    /* ...but the term is adopted with its plan (chunk completion, below), never ahead of it. The FSM's demotion and
     * master id stand; its term raise is undone here. Raised on the advert alone, this radio's old plan would carry
     * (T, oldseq) — and with oldseq above the master's seq it would out-rank the master's real (T, newseq) plan: the
     * next advert would say "newer", the master would wait for this blob, its advert would set push_due here, and the
     * stale plan would replace the master's edit on both radios (about half of all advert orderings, no loss needed).
     * bp_force_master's own rule — a new term starts at seq 0 — is the same invariant: a version may only name the
     * plan it was issued with. */
#ifndef BPW_FAULT_ADVERT_RAISES_TERM     /* R-C3 */
    if (g_ms.term > term0) g_ms.term = term0;
#endif
    /* #119: the step-down itself is saved now (bpw_ms_persist: is_master 0 at the term held), after the raise is undone */
#ifndef BPW_FAULT_STEPDOWN_UNSAVED       /* R-C3: bpwrxhost t_stepdown_saved FAILS */
    if (msr == MS_STEPPED_DOWN) bpw_ms_persist();
#else
    (void)msr;
#endif
    /* A pairing joiner takes its pairing peer's plan whatever its own version (pair_joining_from): it is being
     * enrolled into the peer's net. Its old version says nothing about the new net, and comparing against it would
     * make a retried pairing fail forever (same version, different digest -> MISMATCH, chunk dropped).
     * And regardless of which version is newer: the flag also means "this blob is a pairing handover", and
     * bpw_pair_refuse() keys on it. The initiator always bumps its term (bp_force_master) before it advertises, so
     * theirs > ours is the normal pairing, and a flag set only when theirs <= ours would let a refused plan be ACKed
     * and split the pair. bpwrxhost runs both orders.
     * The adopt flag describes the expected blob, so it is set only where that blob is (re)chosen. Re-evaluated on
     * every advert, a third radio's ordinary (older/equal) advert landing between the pairing advert and its chunks
     * would clear it while the expected blob stayed the pairing's — and bpw_pair_refuse() would return early, so a
     * plan this joiner refused would be ACKed and the pair split. */
#ifdef BPW_FAULT_ADOPT_PER_ADVERT        /* R-C3: re-decided per advert -> bpwrxhost t_third_advert FAILS */
    g_bpw_pair_adopt = joining;
#endif
    if (theirs > ours || joining) {   /* they are newer (or the net we are joining): remember what to expect */
#ifndef BPW_FAULT_PAIR_VERSION_GATED          /* R-C3: the joiner's old version gates the handover -> bpwrxhost FAILS */
        g_bpw_pair_adopt = joining;
#endif
        g_bpw_ver = theirs; g_bpw_total = pay[12]; g_bpw_have = 0; g_bpw_pair_refused = 0;   /* a new blob */
        g_bpw_adopt_master = (uint16_t)((uint16_t)pay[13] | ((uint16_t)pay[14] << 8));
        g_bpw_adopt_term = their_ms;
        g_bpw_adopt_net = bpw_le32(pay + 15);
        /* Snapshot the version compared against: `ours` is the pre-advert version — the same number this branch
         * tested — so it is what the rollback check at completion must use, and it is snapshotted with
         * ver/total/digest because it is part of the same decision. (Were the advert's term raise kept, a joiner at
         * v0.20 hearing a master at v16.0 would become v16.20 and then refuse the master's v16.0 as "not strictly
         * newer" — the term adoption defeating the push it enabled.) */
        g_bpw_ours = g_bpw_pair_adopt ? 0u : ours;   /* a pairing handover is "newer" than nothing */
        for (int i = 0; i < 8; i++) g_bpw_dig[i] = pay[4+i];
    } else if (theirs < ours) {
        /* Note: do not transmit from inside an RX handler. Two reasons, both real: it re-enters the burst path
         * from the path that is draining it, and it would key without the user having enabled auto-TX — a radio
         * transmitting because it received something, unasked and unannounced, is exactly what the auto-TX
         * condition forbids. Flag it and let bpw_service() do it: gated on the setting, and announced like every
         * other advert. */
        g_bpw_push_due = 1u;
        g_bpw_push_to  = g_ctlb_rx.src;   /* the advertiser: push to it, individually, under ARQ */
    } else {
        /* Note: same version — the digests must agree. If they do not, something is wrong that the
         * anti-rollback cannot fix, and neither side can tell which plan is right. Flag it; do
         * not pick one, because a silent auto-resolve makes a real divergence look healed. */
        uint8_t blob[BPW_BLOB_MAX]; uint32_t bn = bp_blob(blob, sizeof blob);
        uint8_t dig[8]; aesfh_cfg_digest(dig, ckey(), ours, blob, bn);
        uint8_t diff = 0; for (int i = 0; i < 8; i++) diff |= (uint8_t)(dig[i] ^ pay[4+i]);
        if (diff) { g_bpw_mismatch = 1; ui_notify(UI_WARN, "FH PLAN MISMATCH"); }
        else        g_bpw_mismatch = 0;
    }
}

/* ---- dispatched from ctlm_deliver() once authenticated. Returns 1 if the type was ours. ------- */
static int bpw_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{
    /* Replay is already enforced, upstream. ctlm_open() opens twice — once to learn (idx,type),
     * then again against that pair's high-water counter — so by the time a handler runs the message
     * is authentic and not a replay. Re-opening here with high_water = 0 is the established
     * convention (the dispatcher hands on the raw buffer, not its payload), not a missing check. */
    uint8_t t, pay[64], plen; uint16_t idx; uint32_t ctr;
    if (type != AESFH_CT_CFG_ADVERT && type != AESFH_CT_CFG_CHUNK && type != AESFH_CT_CFG_GRANT && type != AESFH_CT_CFG_REG)
        return 0;
    if (!aesfh_ctrl_open(msg, mlen, ckey(), &t, &idx, &ctr, pay, &plen, 0)) { g_bpw_rejected++; return 1; }

    /* CFG_REG: a page of the net's member registry — merged, or a conflict reported (net_reg.inc.c) */
    if (type == AESFH_CT_CFG_REG) { (void)nreg_rx_page(pay, plen); return 1; }

    /* CFG_GRANT: a mastership grant. If it names this radio, ms_on_grant adopts new_term and makes it master. */
    if (type == AESFH_CT_CFG_GRANT) {
        if (plen < 4u) { g_bpw_rejected++; return 1; }
        uint16_t to_id    = (uint16_t)pay[0] | ((uint16_t)pay[1] << 8);
        uint16_t new_term = (uint16_t)pay[2] | ((uint16_t)pay[3] << 8);
        g_bpw_grant_rx++;
        /* #118: a radio with no plan on its channel cannot take mastership. It could never assert — bpw_service advertises
         * only with a plan (bp_total), and an empty plan must never be advertised: the net would adopt it at the new term —
         * so the granter would reclaim at term+2 while this radio sat saved as master (bench, 2026-12-03). Refused,
         * and said here; the granter's reclaim says the grant was not taken. */
#ifndef BPW_FAULT_GRANT_WITHOUT_PLAN     /* R-C3: bpwrxhost t_grant_needs_plan FAILS */
        if (to_id == g_ms.self_id && !bp_total()) { g_bpw_grant_noplan++; ui_notify(UI_WARN, "FH GRANT REFUSED (no plan)"); return 1; }
#endif
        const int gr = ms_on_grant(&g_ms, to_id, new_term, k_ticks);
        /* a grant to this radio refused as stale (its heard term is above the granter's) is said, not swallowed: the
         * granter reclaims and retries forever and nothing on either radio would say why */
        if (gr == MS_REFUSED) { g_bpw_grant_refused++; ui_notify(UI_WARN, "FH GRANT REFUSED (stale)"); }
        if (gr == MS_ADVERTISE) g_bpw_adv_due = 1u;   /* a repeated grant already held: re-assert, so the granter hears it */
        if (gr == MS_BECAME_MASTER) {
            /* Note: no TX from this RX handler (bpw_service keys). This radio is master now; flag it and let
             * bpw_service() advertise — the advert (master_id=self, new term) demotes the old master via ms_on_advert.
             * Persist: the term moved bp_version(), same as ms_on_advert's adoption below saves it. */
            g_bpw_adv_due = 1u;
            g_bp_term = g_ms.term;   /* the selected channel's plan, re-issued under the granted term */
            /* a mastership term that did not persist comes back lower after a reboot: say so */
            if (bandplan_save()) ui_notify(UI_INFO, "FH MASTER (granted)"); else ui_notify(UI_WARN, "FH MASTER NOT SAVED");
        }
        return 1;
    }

    if (type == AESFH_CT_CFG_ADVERT) {
        if (plen < BPW_ADV_LEN) { g_bpw_rejected++; return 1; }
        g_bpw_adv_rx++;
        bpw_on_advert(pay);
        return 1;
    }

    /* CFG_CHUNK */
    if (plen < 7u) { g_bpw_rejected++; return 1; }
    uint32_t ver = (uint32_t)pay[0] | ((uint32_t)pay[1]<<8) | ((uint32_t)pay[2]<<16) | ((uint32_t)pay[3]<<24);
    uint8_t off = pay[4], total = pay[5], n = pay[6];
    g_bpw_chunk_rx++;
#ifndef BPW_FAULT_REFUSAL_NOT_STICKY      /* R-C3: a resent chunk after the refusal is ACKed -> check_bandplan_wire FAILS */
    if (g_bpw_pair_refused) { ctlb_resp_refuse(); return 1; }   /* still refused: no ACK, the initiator gives up */
#endif
    /* #175: a group push's first chunk names its own blob (bpw_push_of). Where no advert named this one — the advert's over
     * was lost — the chunk's announcement runs the advert's own handler, so the expectation it sets is the one an advert
     * would have set (or none, for a plan this radio already holds or that is another channel's). Where the advert WAS heard
     * the handler has already judged this blob — for a plan this radio holds it set no expectation — and is not run again. */
#ifndef BPW_FAULT_CHUNK_UNNAMED          /* R-C3: bpwrxhost t_chunk_names_its_plan FAILS (the chunk alone is dropped) */
    if (off == 0u && (uint32_t)plen >= 7u + (uint32_t)n + BPW_ANNOUNCE_LEN && (ver != g_bpw_ver || total != g_bpw_total)
#ifndef BPW_FAULT_NAMED_AFTER_ADVERT     /* R-C3: bpwrxhost t_chunk_names_its_plan FAILS (named +1 beside a heard advert) */
        && (ver != g_bpw_adv_seen_ver || bpw_le32(pay + 7u + n) != g_bpw_adv_seen_dig)
#endif
       ) {
        uint8_t adv[BPW_ADV_LEN];
        bpw_advert_from(adv, pay, total, pay + 7u + n);
        g_bpw_named++;
        bpw_on_advert(adv);
    }
#endif
    if (ver != g_bpw_ver || total != g_bpw_total) return 1;   /* not the blob we were told to expect */
    if (off != g_bpw_have) return 1;                          /* gap or replay: wait for a re-push */
    if ((uint32_t)off + n > BPW_BLOB_MAX || 7u + (uint32_t)n > plen) return 1;
    for (uint8_t i = 0; i < n; i++) g_bpw_blob[off + i] = pay[7 + i];
    g_bpw_have = (uint8_t)(off + n);
    if (g_bpw_have != g_bpw_total) return 1;                  /* more to come */

    /* Complete. Note: the digest is checked before the bytes are believed, and the anti-rollback with
     * it: aesfh_cfg_accept() refuses anything not strictly newer, so a replayed old plan cannot
     * un-do an edit. Only then is the blob parsed, and every range re-validated. */
    /* ...against the version held now as well as the one the advert was compared with: a `plan force`, a received grant
     * or a reclaim between the advert and the last chunk raises it, and the older blob would then set the term back
     * (with is_master kept) and be saved. A pairing adopt is the one deliberate exception (it replaces any net). */
#ifndef BPW_FAULT_COMPLETE_STALE_VERSION     /* R-C3 */
    if (!g_bpw_pair_adopt && g_bpw_ver <= bp_version()) { g_bpw_rejected++; g_bpw_have = 0; return 1; }
#endif
    if (!aesfh_cfg_accept(g_bpw_ours, g_bpw_ver, ckey(), g_bpw_blob, g_bpw_total, g_bpw_dig)) {
        g_bpw_rejected++; g_bpw_have = 0; bpw_pair_refuse(); return 1;
    }
    /* The plan is built and checked as a candidate; g_bp changes once, below, under g_bus (#179) — or not at all, when the
     * plan is another channel's. */
    bandplan_t cand;
    if (!bpw_deserialise(g_bpw_blob, g_bpw_total, &cand)) {
        g_bpw_rejected++; g_bpw_have = 0; bpw_pair_refuse();
        ui_notify(UI_WARN, "FH PLAN REFUSED");
        return 1;
    }
    /* Adopt the version. Mastership is not decided here: the advert that triggered this push already ran
     * ms_on_advert(), which owns the term rules. Two tempting alternatives are both wrong:
     *   1. ms_init(..., 0) unconditionally — which demotes this radio every time it accepts a peer's ordinary edit
     *      (same term, higher seq). Mastership is the term's business.
     *   2. re-running ms_on_advert() here with from_idx as the master — which conflates "who sent these bytes" with
     *      "who is master", and is wrong the moment a plan is relayed.
     * Note: the term must still be adopted, or this radio's version stays below the peer's and it would ask for the
     * same plan forever. This is the only place it is: the advert's raise is undone (the FSM remembers it as
     * term_heard), so the term arrives with its plan. */
    /* The plan's version is the channel's; mastership's term follows the advertiser's (it can only rise — never below
     * a term this radio holds from another channel's plan — except for a pairing, below, which replaces the net) */
    const uint16_t new_term = (uint16_t)(g_bpw_ver >> 16), new_seq = (uint16_t)(g_bpw_ver & 0xFFFFu);
    /* Where the plan is filed (#114; operator 2026-12-02 "Same freq + CC channel"): an ordinary adoption's advert named
     * this radio's channel in use (checked on the advert), so it is that channel's. A pairing's plan is the net's channel's
     * — the advertiser's net (bpw_chan_net, with its own Cc) — filed on this radio's channel of that frequency and colour
     * code (chan_slot_for_net: the channel in use when it is one, else the lowest-numbered, else the channel in use). */
#ifndef BPW_FAULT_FILE_IN_USE        /* R-C3: bpwrxhost t_join_files_by_net FAILS (every plan on the channel in use) */
    const int file_slot = g_bpw_pair_adopt ? chan_slot_for_net(g_bpw_adopt_net, g_bpc_slot) : g_bpc_slot;
#else
    const int file_slot = g_bpc_slot;
#endif
    const uint16_t ms_term0 = g_ms.term;
    if (g_bpw_pair_adopt || g_bpw_adopt_term > g_ms.term) g_ms.term = g_bpw_adopt_term;
    /* #120: a strictly higher term from another master demotes — ms_on_advert's own rule for such a term, applied where the
     * term actually arrives. The advert that announced this plan normally demoted already; this is the case where it did
     * not hold: an advert lost, or a step-down undone by a reload before #119 (bench, 2026-12-03: a radio took the new master's
     * T31 plan while still master and saved itself master at T31 beside it). An advert naming no master (0xFFFF) demotes
     * no one (MS_FAULT_NOBODY_DEMOTES' rule); a plan naming this radio is its own. */
#ifndef BPW_FAULT_ADOPT_KEEPS_MASTER     /* R-C3: bpwrxhost t_adopt_demotes FAILS */
    if (!g_bpw_pair_adopt && g_bpw_adopt_term > ms_term0 && g_ms.is_master &&
        g_bpw_adopt_master != g_ms.self_id && g_bpw_adopt_master != 0xFFFFu) {
        g_ms.is_master = 0u; g_ms.master_id = g_bpw_adopt_master; g_ms.ho_pending = 0u;
    }
#else
    (void)ms_term0;
#endif
    /* A pairing joiner follows the peer's net: it may have been a master (or ahead) in its old one, which
     * ms_on_advert refused to override (a lower/equal term). The pairing is the deliberate act that ends that. */
    if (g_bpw_pair_adopt) { g_ms.is_master = 0u; g_ms.master_id = g_bpw_adopt_master; g_ms.ho_pending = 0u;
                            /* ...and the old net's heard term ends with it: a joiner at term 9 adopting a net at 4
                             * would refuse every advert below 9 for good (frozen mastership, two masters after a grant) */
#ifndef BPW_FAULT_ADOPT_KEEPS_HEARD     /* R-C3 */
                            g_ms.term_heard = g_ms.term;
#endif
                            g_bpw_pair_adopt = 0u; }
    g_bpw_have = 0; g_bpw_mismatch = 0; g_bpw_applied++;
    int saved;
    if (file_slot != g_bpc_slot) {
        /* another channel's: held (or filed, outside a pairing's decision) for that channel; the channel in use keeps the
         * plan it hopped. Mastership is the net's either way (above), and it is saved with the filed plan. */
        g_bpw_filed.bp = cand; g_bpw_filed.term = new_term; g_bpw_filed.seq = new_seq;
        g_bpw_filed.slot = (int16_t)file_slot; g_bpw_filed.held = 1u; g_bpw_filed_other++;
        saved = pair_pend_defer_plan(&g_pend) ? 1 : bpw_filed_commit();   /* pending: pair_decide commits or drops it */
    } else {
        g_bpw_filed.held = 0u;
        /* the adopted plan becomes the hop set in one step, under g_bus (#179): a CHUNK is delivered on the console's idle
         * loop, off the bus, while the service's dwell tick reads the set. The save below stays outside it. */
        k_mutex_lock(&g_bus);
        g_bp = cand; g_bp_term = new_term; g_bp_seq = new_seq;
        if (bp_total()) g_hop_mode = 1;
#ifndef BPW_FAULT_ADOPT_NO_RELAND   /* R-C3: bpwrxhost FAILS */
        g_fh_last_ctr = 0xFFFFFFFFu;    /* an adopted plan re-lands at the next service tick: the landing guard would keep
                                         * the old set's channel up to 8 s (to the next dwell edge) while the master already
                                         * hops the new one */
#endif
        k_mutex_unlock(&g_bus);
        /* survive the reboot, like any adopted config — and say when it did not: a plan that arrives after the pairing's
         * confirm is saved here, not by pair_decide, so its failure would never reach the wizard */
        saved = bandplan_save();
    }
    /* A plan that spans both bands is a warning, not an info. This is the path where nobody asked a question: the plan
     * arrived, nobody typed anything, and `plan show`'s configure-time warning is never reached. Every range is
     * individually legal so the accept above is correct, but a two-band plan is worth saying so on the screen. The
     * file already uses UI_WARN for this shape of problem (FH PLAN MISMATCH above), so this follows it rather than
     * inventing a second convention. */
    if (!saved)                ui_notify(UI_WARN, "FH PLAN NOT SAVED");
    else if (bp_spans_bands()) ui_notify(UI_WARN, "FH PLAN SPANS BANDS");
    else                       ui_notify(UI_INFO, "FH PLAN UPDATED");
    pair_plan_arrived(saved);                     /* a pairing's last step (a no-op outside one) */
    return 1;
}

/* ---- what `plan show` prints about sync. Lives here because this unit owns the counters, and
 * bandplan_store.inc.c is included earlier — functions cross, variables do not.
 * Note: adv-rx=0 on a paired pair means the peer has never been heard at all, which is a different
 * problem from "heard and disagreed"; on the glass they look identical. `rejected` counts a blob
 * that arrived and was refused (stale version, bad digest, or a range this build will not accept),
 * which is different again from one that never arrived. */
/* Pairing hands the plan over, with the initiator as master.
 * Why this is needed at all: pairing establishes the root seed and nothing else, but the hop channel is
 * f(seed, time, range) — aesfh_hop_index(seed,slot,ctr,hop_N()) then hop_freq_hz(idx) — so two correctly paired
 * radios with different ranges land on different frequencies (measured: one radio with N=6 [440000..440125] on
 * 440025, the other with N=8 [440000..440175] on 440075 — both paired, 50 kHz apart, both silent). And with Plan
 * Advert off the CFG_ADVERT never runs, so g_bpw_mismatch is never set and the "FH PLAN MISMATCH" warning cannot
 * fire: the divergence would be undetectable, and presents as a PLL/RF fault.
 * How, and why this is not a new mastership path: the initiator takes the existing bp_force_master()
 * route (ms_force: term+1, is_master, seq reset to 0). A new term makes its plan strictly newer, so
 * the joiner's aesfh_cfg_accept() anti-rollback accepts it and ms_on_advert steps the joiner down by
 * the one rule that already resolves split brain. Pushing bytes without bumping the term would be
 * refused by the peer whenever its seq happened to be higher; and re-deriving mastership from "who
 * sent these bytes" is the second of the two wrong alternatives recorded above.
 * Note: runs even with Plan Advert off, deliberately. That setting governs the autonomous periodic advert — a radio
 * keying unasked, which is the surprise it exists to prevent. Pairing is an explicit user action that already
 * transmits, so handing the plan over inside it is not autonomous keying. It still goes out from bpw_service
 * (never from a handler) and is still announced on the screen like every other key. */
/* A count, not a flag — the handover retries: one unacknowledged advert + chunk over a lossy half-duplex link is a
 * one-shot pattern this transport fails on (measured: the joiner got the chunk in one run and neither message in the
 * next, nothing distinguishing them but luck), so the sender repeats — the retry belongs on the side that knows it
 * sent something. Bounded and spaced. No early stop: the joiner does not advert on adoption (the periodic advert is
 * gated on the Plan Advert setting), so there is nothing for the initiator to listen for. Three tries spaced 8 s is
 * ~21 s of PA across the whole handover — bounded and cheap. */
#define BPW_PAIR_TRIES    3u
#define BPW_PAIR_GAP_MS 8000u
static uint8_t  g_bpw_pair_due  = 0;    /* a pairing completed as initiator: pushes remaining */
static uint32_t g_bpw_pair_next = 0;    /* g_menu_ms deadline for the next retry (0 = send now) */
static uint32_t g_bpw_pair_push = 0;    /* how many times it was done (reported below) */
static uint32_t g_bpw_pair_peer = 0;    /* the joiner's DMR id (its pairing REPLY's source); 0 = unknown */
/* The handover is a step of the pairing: the wizard says PAIRED only once it was delivered, so its outcome is
 * kept here — 0 none, 1 running, 2 delivered (every message ACKed under stock's ARQ), 3 failed. Delivery is read off
 * the ARQ itself: nothing else uses it during a pairing (the handover's own messages are the only individual sends),
 * so "slot clear and queue empty with no new give-up" is exactly "every message of it was ACKed". */
static uint8_t  g_bpw_ho = 0, g_bpw_ho_noclock = 0;
/* the one writer of g_bpw_ho: while it is 1 (handover in flight) the ARQ is the handover's (g_ctlb_arq_excl) */
static void bpw_ho_set(uint8_t v) {
    g_bpw_ho = v;
#ifndef BPW_FAULT_HO_NO_EXCL
    g_ctlb_arq_excl = (uint8_t)(v == 1u);
#endif
}
static uint32_t g_bpw_ho_fail0 = 0;
static int bpw_pair_handover_state(void)
{
    if (g_bpw_ho == 1 && !g_bpw_pair_due) {             /* every send has been made: now it is the ARQ's verdict */
        if (g_ctlb_arq_failed != g_bpw_ho_fail0)          bpw_ho_set(3);
        else if (!g_ctlb_arq.active && !g_ctlb_arq_qn)    bpw_ho_set(2);
    }
    return g_bpw_ho;
}
static int bpw_pair_handover_noclock(void) { return g_bpw_ho_noclock; }
/* the pairing ended without succeeding: stop handing the plan over (pending tries and what the ARQ holds) */
static void bpw_pair_handover_abort(void)
{
    /* A failed handover (3) still holds its queued chunks — the ARQ gives up on one message and, in the same pass, may
     * load the next. pair_service reads the state (1 -> 3) before it finishes, so aborting only at 1 would let the
     * joiner go on to adopt the new-root plan the initiator has just undone (a split pair). */
#ifdef BPW_FAULT_ABORT_RUNNING_ONLY
    if (g_bpw_ho == 1) ctlb_arq_abort();
#else
    if (g_bpw_ho == 1 || g_bpw_ho == 3) ctlb_arq_abort();
#endif
    g_bpw_pair_due = 0; bpw_ho_set(0);
}
/* A pairing starts with no handover outcome (#141). The outcome outlives its pairing — a finished one leaves "delivered"
 * (2) for the wizard that read it — and a join reads it before its own handover has started: pair_service checks the
 * verdict on every PLAN pass, and a join's plan waits for its CONFIRM to air. The previous join's "delivered" then
 * finished the next one DONE on its first pass, nothing handed over: a split (HW 2026-12-06 03:43Z — the master stored a
 * member that never had the key; its second join since boot, no reboot between). Called by pair_arm, on both roles. A
 * handover left running or failed is stopped as an abort stops it. */
static void bpw_pair_handover_new(void)
{
    bpw_pair_handover_abort();
    g_bpw_ho_noclock = 0;
}
/* What a pairing may change in the plan, taken before it starts and put back by an undo. Reloading the stored record
 * instead (bandplan_load) would return early on a blank or old page — so a radio running compiled-in defaults would keep
 * the pairing's bp_force_master (term+1, is_master) or the joiner's adopted plan, claim plan + time mastership, and stop
 * background time sync: not "nothing was changed". RAM is what the radio was running, stored or not, so the snapshot is
 * RAM. Called by pair_hold (pair_wire.inc.c) and pair_decide's undo. */
static struct { bandplan_t bp; ms_state ms; uint16_t seq, term; int hop_mode; uint8_t held; } g_bpw_pair_snap;
static void bpw_pair_snapshot(void)
{
    g_bpw_pair_snap.bp = g_bp; g_bpw_pair_snap.ms = g_ms; g_bpw_pair_snap.seq = g_bp_seq; g_bpw_pair_snap.term = g_bp_term;
    g_bpw_pair_snap.hop_mode = g_hop_mode; g_bpw_pair_snap.held = 1u;
}
static void bpw_pair_restore(void)
{
    g_bpw_filed.held = 0u;              /* #114: a pairing's plan held for another channel goes with the undo */
    if (!g_bpw_pair_snap.held) return;
#ifndef BPW_FAULT_UNDO_NO_RESTORE        /* R-C3: the undo keeps the pairing's mastership/plan -> bpwrxhost FAILS */
    k_mutex_lock(&g_bus);               /* the hop set changes under g_bus (#179): the undo runs off it (pair_decide) */
    g_bp = g_bpw_pair_snap.bp; g_ms = g_bpw_pair_snap.ms; g_bp_seq = g_bpw_pair_snap.seq; g_bp_term = g_bpw_pair_snap.term;
    g_hop_mode = g_bpw_pair_snap.hop_mode;
    k_mutex_unlock(&g_bus);
    /* ...but this radio's id is today's: a Radio ID change while the pairing was undecided would otherwise be rolled back
     * with the snapshot (grants to the new id ignored, adverts naming the old one) */
#ifndef BPW_FAULT_UNDO_ROLLS_ID     /* R-C3 */
    ms_set_self(&g_ms, (uint16_t)rid_dmr_id());
#endif
#endif
    g_bpw_pair_snap.held = 0u;
}
static void bpw_pair_restore_drop(void) { g_bpw_pair_snap.held = 0u; }
static int bpw_pair_master_push(uint32_t peer)
{
    bpw_ho_set(0); g_bpw_ho_noclock = 0;
    if (!bp_total()) return 0;          /* no plan to hand over — nothing to do, and nothing to say */
    (void)bp_force_master();            /* term+1, seq 0 — the one sanctioned mastership path */
    /* Persist it: the radios must retain this state after a reboot. bp_force_master() deliberately does not save — its
     * comment reserves that for the explicit `plan save`, which is right for the menu's Take Master. Pairing is the
     * deliberate act here, and the joiner already saves on adopt ("survive the reboot, like any adopted config"), so not
     * saving on this side would leave the two ends asymmetric: the joiner would come back with the new term and the
     * initiator without it, handing mastership to the radio that was told to follow. */
    if (!bandplan_save()) ui_notify(UI_WARN, "FH MASTER NOT SAVED");
    /* With the joiner's id, one pass under stock's ARQ — advert then chunks, each ACKed and resent until it is
     * (7.5 s x 5), in order. Without an id (it should always be known here) the three blind group tries remain. */
    /* The handover starts with the ARQ empty. Its verdict is read off the shared ARQ (give-up counter, "slot clear and
     * queue empty") and its advert + chunks must all fit the queue — so a message already under ARQ (a `ctl send`, or a
     * previous handover's tail) would either fill the queue (the push refused: "failed") or, by its own ACK or give-up,
     * decide this pairing. Pairing is the user's deliberate act and supersedes it; counted in arq-aborted. */
#ifndef BPW_FAULT_HO_STARTS_OCCUPIED     /* R-C3: the handover inherits an occupied ARQ -> bpwrxhost FAILS */
    ctlb_arq_abort();
#endif
    g_bpw_pair_peer = peer;
    g_bpw_pair_due  = peer ? 1u : BPW_PAIR_TRIES;   /* bpw_service owns the keying, as it does for every advert */
    g_bpw_pair_next = 0u;               /* 0 => the first one goes on the next service pass */
    bpw_ho_set(1); g_bpw_ho_fail0 = g_ctlb_arq_failed;
    return 1;
}

/* A JOIN's plan handover (pair_wire.inc.c): the inviter's plan, to the joiner, as a pairing hands it over — individually
 * under stock's ARQ, advert then chunks, the pairing's outcome read off it — but WITHOUT a new term. The inviter is the
 * net's master already and changes nothing of its own: no seizure, no save. The joiner adopts it as its pairing peer's
 * (pair_joining_from: whatever its own version), and with it the master's term and identity. 1 = started. */
static int bpw_join_push(uint32_t peer)
{
    bpw_ho_set(0); g_bpw_ho_noclock = 0;
    if (!bp_total() || !peer) return 0;
#ifdef BPW_FAULT_JOIN_SEIZES          /* R-C3: the join's handover seizes mastership like a pairing's -> bpwrxhost FAILS */
    (void)bp_force_master();
#endif
    ctlb_arq_abort();                   /* the handover starts with the ARQ empty (bpw_pair_master_push says why) */
    g_bpw_pair_peer = peer;
    g_bpw_pair_due  = 1u;               /* bpw_service keys it */
    g_bpw_pair_next = 0u;
    bpw_ho_set(1); g_bpw_ho_fail0 = g_ctlb_arq_failed;
    return 1;
}

static void bpw_report(void)
{
    puts_("  sync: adv tx="); putdec(g_bpw_adv_tx); puts_("/rx="); putdec(g_bpw_adv_rx);
    puts_("  chunk tx="); putdec(g_bpw_chunk_tx); puts_("/rx="); putdec(g_bpw_chunk_rx);
    puts_("  applied="); putdec(g_bpw_applied); puts_(" rejected="); putdec(g_bpw_rejected);
    puts_(" other-net="); putdec(g_bpw_othernet);         /* another channel's adverts / plans, left alone */
    puts_(" named="); putdec(g_bpw_named);                /* chunks that named their own plan, its advert missed (#175) */
    puts_("  pair-handover="); putdec(g_bpw_pair_push);   /* plans handed over as the pairing initiator */
    puts_(" filed-other="); putdec(g_bpw_filed_other);   /* pairing plans filed on the net's channel, not the one in use (#114) */
    puts_("\n  grant tx="); putdec(g_bpw_grant_tx); puts_("/rx="); putdec(g_bpw_grant_rx); puts_(" refused="); putdec(g_bpw_grant_refused);
    puts_(" noplan="); putdec(g_bpw_grant_noplan);        /* grants to this radio refused: no plan to assert with (#118) */
    puts_(" reclaim="); putdec(g_bpw_reclaim);            /* grant/reclaim mastership handover */
    puts_(" reg-tx-fail="); putdec(g_bpw_reg_tx_fail);    /* registry sends refused before the air (`plan net`) */
    if(g_bpw_mismatch)
        puts_("\n  Warning: PLAN MISMATCH — a peer advertised the SAME version with a DIFFERENT digest."
              " Neither side can tell which is right; compare and re-save.");
    putc_('\n');
}

/* Called from the service poll. Cheap and non-blocking: it does nothing at all unless the user
 * enabled it, a plan exists, and the interval has elapsed.
 * Note: never while the PA is up or a call is in progress. Config sync is housekeeping; it must not
 * interrupt or talk over voice, and it must not add a second claimant to a keyed transmitter. */
/* Key under g_bus. bpw_service runs in the console thread's idle loop (main.c wait_key, for its 6 KB stack); an
 * advert or a plan push keyed without the bus ran a full DMR entry + a data-burst key over the SCT while t_service was
 * mid-transaction: hundreds of bus-unowned frames in one pairing, the HPI stream slipped a byte and the SCT refused
 * everything (0x0f odd byte) until power-cycled. The gates above each send read RAM only, so they stay lock-free
 * (locking every idle pass would stall the PTT poll); the bus is taken only around the keying, and the call/PA guard is
 * re-checked once it is held, because the service may have started a call while it waited.
 * One bracket: the body is ctl_burst_tx.inc.c's (ctlb_key_begin/end), so the ARQ keyer and this one cannot drift
 * apart. These names stay so every send site above reads the same. */
static int  bpw_key_begin(void) { return ctlb_key_begin(); }
static void bpw_key_end(void)   { ctlb_key_end(); }

/* The Hop Plan page's Send to Net requests the send; bpw_service keys it. The page runs from settings_drain() — no
 * bus, no bracket — so it must never key itself (check_ctl_keyers rule 7). The console's `plan push` is the same
 * request (R-U1, check_ui_console_parity rule 8). Refused with no seed: bpw_service does nothing until there is one,
 * so a request taken now would key unannounced at the next pairing. */
static int bpw_net_request(void)
{
    if (!ctlm_seed_present()) return 0;
    g_bpw_net_due = 1u;
    return 1;
}
/* Send to Net, keyed here inside the bracket and called only from bpw_service. Keyed from settings_drain() (no bus, no
 * bracket) it brought the master's SCT down mid-push (codec NOREPLY through the SCT relay + E-0202) and the slave got the
 * chunks alone, which a peer drops when no advert named the blob. So: the advert first, then the chunks, to the group —
 * for the page and for the console's `plan push` alike. A group send is unacknowledged (stock gives it no retry): a peer
 * that missed it converges at the next advert exchange.
 * #111: on a master in a net an edit is a DRAFT (plan_edit.inc.c) and the radio still hops the plan its slaves have, so
 * this airs the draft there — under the version its save will carry, asked before the air — and only after that airing
 * does the master switch to it (plan_draft_install: install, re-land, save). Installed first, the master hopped onto the
 * new set and aired off the slaves' channels: none heard it and the net split. g_bpw_net_due stays set while it cannot
 * run yet. */
static void bpw_net_send(void)
{
    if (g_bpw_ho == 1) return;                    /* a handover owns the ARQ: still due */
    uint16_t dt = 0u, ds = 0u, dm = 0u;
    const int draft = plan_draft_held();
    if (draft) {
        const int iv = plan_draft_issue(&dt, &ds, &dm);
        if (iv == PLAN_SAVE_PENDING || iv == PLAN_SAVE_BUSY) return;   /* not now: still due */
        if (iv != PLAN_SAVE_OK) { g_bpw_net_due = 0u; ui_notify(UI_WARN, "PLAN: SEND FAILED"); return; }
    }
    if (!bpw_key_begin()) return;                 /* not now: still due */
    g_bpw_net_due = 0u;
    const bandplan_t *sp = draft ? plan_shown() : &g_bp;
    const uint32_t sv = draft ? ms_version(dt, ds) : bp_version();
    const int sent = bpw_advert_of(0u, sp, sv) && bpw_push_of(0u, sp, sv);   /* the order is gated: check_bandplan_wire */
    bpw_key_end();
#ifndef BPW_FAULT_DRAFT_NOT_INSTALLED   /* R-C3: bpwrxhost t_send_draft FAILS (the master stays on the old plan) */
    if (sent && draft && plan_draft_install(dt, ds, dm) != PLAN_SAVE_OK) { ui_notify(UI_WARN, "PLAN SENT, NOT SAVED"); return; }
#endif
    ui_notify(sent ? UI_INFO : UI_WARN, sent ? "PLAN SENT" : "PLAN: SEND FAILED");
}
static void bpw_service(uint32_t now_ms)
{
    if (!ctlm_seed_present()) return;
    if (g_tx_active || radio_rx_call_active()) return;   /* never over a call or a keyed PA */
    /* And never while a console command owns the radio. bpw_service keys, and keying from the service thread while the
     * console thread is already driving a keyed exchange of its own rebooted a pairing initiator mid-beacon (every TX
     * counter back at baseline, all pairing state gone). g_radio_cmd_owns is the mechanism that already exists for
     * exactly this — radio_rx_service() stands off on it (mode_dmr.inc.c) — and a keying service has more reason to
     * respect it, not less. The advert is not urgent: it simply goes out on the next service pass after the command
     * hands the radio back. */
    if (g_radio_cmd_owns) return;
    nreg_service();                                      /* a merged registry is stored here, never mid-call */
    /* The registry after a join (and `plan net send`) — part of the user's invite, so above the Plan Advert gate; a group
     * send, after the joiner's linger, when both radios are back on the net's channel. Not a plan's business: a net
     * with no hop plan sends it too. It waits for a handover or a grant in flight (they own the keyer's turn).
     * #155: a join's new member is also sent it individually, under the ARQ (ACKed, resent until it is): it is the one
     * radio that must have it, so its delivery is confirmed rather than assumed from two unacknowledged group tries. Once
     * its pages are queued, not again; a refusal (ARQ queue full, no clock) leaves it owed to the next try.
     * (RETRACTED 2026-12-08: this said the group tries were lost to half duplex — the joiner keying its own first
     * airings. That was inferred, never observed: the joiner that missed them was HOPPING — a join arms the net's plan
     * — while the bench master's hopping had been cleared for the run. Held on the master's channel from its linger,
     * the joiner merged the registry in 3 joins of 3, its own airings ending 0.3-0.4 s before the registry's began.
     * One joiner moved there ~10 s before the registry aired, after 2 min hopping, also missed it: cause unobserved.) */
    if (nreg_bcast_due(now_ms) && g_bpw_ho != 1 && !g_bpw_pair_due && !g_bpw_grant_due) {
        if (!bpw_key_begin()) return;                 /* not now: still due */
        nreg_bcast_done(now_ms);
        const int ok = bpw_reg_send();
#ifndef BPW_FAULT_JOINER_GROUP_ONLY     /* R-C3: bpwrxhost t_reg_bcast FAILS */
        if (g_nreg_bcast_to && bpw_reg_send_to(g_nreg_bcast_to)) g_nreg_bcast_to = 0u;
#endif
        if (ok) ui_notify(UI_INFO, "NET LIST SENT"); else ui_notify(UI_WARN, "NET LIST NOT SENT");
        bpw_key_end();
        return;
    }
    if (!bp_total()) {                                   /* everything below is the plan's — */
        /* — but a net master's DRAFT (#111) for a channel with no plan yet: its first plan waits as a draft too, and its
         * Send to Net is how it reaches the net */
#ifndef BPW_FAULT_FIRST_DRAFT_STUCK     /* R-C3: bpwrxhost t_send_draft FAILS (the first plan of a channel is never sent) */
        if (g_bpw_net_due && plan_draft_held()) bpw_net_send();
#endif
        return;
    }

    /* The reclaim. If a grant this radio issued was never asserted by its deadline, take mastership back at term+2
     * (ms_tick). k_ticks is the same clock ms_grant stamped ho_deadline_ms with. Autonomous (above the auto-TX gate) so
     * the FSM's "never a moment with no master" holds; bounded — ms_tick returns MS_NOTHING unless ho_pending, i.e. a
     * user ran `plan grant`.
     * A reclaim cancels the grant still being aired: sending CFG_GRANT on after this radio took mastership back would
     * let the successor adopt term+1 while both radios asserted master. */
    /* The reclaim is said: a grant the successor refused (#118: no plan; or stale) or never heard would otherwise end in
     * an unexplained "FH MASTER ASSERT" on the radio that granted it. */
    if (ms_tick(&g_ms, k_ticks) == MS_ADVERTISE) { g_bpw_reclaim++; g_bpw_adv_due = 1u;
#ifndef BPW_FAULT_GRANT_SURVIVES_RECLAIM     /* R-C3 */
                                                   g_bpw_grant_due = 0u;
#endif
                                                   g_bp_term = g_ms.term;   /* the selected plan, under the reclaimed term */
                                                   ui_notify(UI_WARN, "FH GRANT NOT TAKEN");
                                                 }

    /* Send the grant (`plan grant`) — user-initiated, above the gate, like the pairing handover. Reuses
     * g_bpw_pair_next for TX spacing (the two handovers never overlap in practice, and sharing the pace is harmless —
     * it only throttles keying).
     * A grant goes out only while it is still the handover this radio promised (pending, to that successor, for the next
     * term): any other change of mastership (a `plan force`, a pairing push, an advert step-down, a `plan load`, a
     * pairing undo) cancels it, or the successor would adopt term+1 next to a forced master. */
#ifndef BPW_FAULT_GRANT_SURVIVES_CHANGE     /* R-C3 */
    /* "the next term" is the one above every term seen, as bpw_grant_arm minted it: comparing the held term would
     * cancel every grant of a master whose heard term is above its own before it aired */
    if (g_bpw_grant_due && !(g_ms.ho_pending && g_ms.ho_to == g_bpw_grant_to && (uint16_t)(ms_term_seen(&g_ms) + 1u) == g_bpw_grant_term))
        g_bpw_grant_due = 0u;
#endif
    if (g_bpw_grant_due) {
        if (g_bpw_pair_next && (int32_t)(now_ms - g_bpw_pair_next) < 0) return;
        g_bpw_grant_due--;
        g_bpw_pair_next = now_ms + BPW_PAIR_GAP_MS; if (!g_bpw_pair_next) g_bpw_pair_next = 1u;
        if (!bpw_key_begin()) { g_bpw_grant_due++; return; }   /* not now: the try is not spent */
        /* the registry first: mastership is granted with what the master knows of the net (net_reg.inc.c) */
#ifndef BPW_FAULT_GRANT_WITHOUT_REG     /* R-C3: bpwrxhost t_grant_carries_registry FAILS */
        (void)bpw_reg_send();
#endif
        if (bpw_send_grant(g_bpw_grant_to, g_bpw_grant_term)) ui_notify(UI_INFO, "FH GRANT TX");
        bpw_key_end();
        return;
    }

    /* Assert mastership after a grant-received or a reclaim: advertise the new term (which demotes
     * the old master via ms_on_advert). Above the auto gate — it completes a handover, like g_bpw_pair_due. */
    if (g_bpw_adv_due) {
        g_bpw_adv_due = 0u;
        if (!bpw_key_begin()) { g_bpw_adv_due = 1u; return; }   /* not now: keep it due */
        if (bpw_advert()) { if (bandplan_save()) ui_notify(UI_INFO, "FH MASTER ASSERT");
                            else                 ui_notify(UI_WARN, "FH MASTER NOT SAVED"); }
        bpw_key_end();
        return;
    }

    /* The pairing handover is not gated on Plan Advert — see bpw_pair_master_push() for why.
     * It sits above the setting check and below the call/PA guards, deliberately: a user action
     * may key, but nothing may key over a call. */
    if (g_bpw_pair_due) {
        if (g_bpw_pair_next && (int32_t)(now_ms - g_bpw_pair_next) < 0) return;  /* spacing */
        g_bpw_pair_due--;
        g_bpw_pair_next = now_ms + BPW_PAIR_GAP_MS;
        if (!g_bpw_pair_next) g_bpw_pair_next = 1u;
        /* Advert first, then the chunks. The chunk handler drops every chunk at its first guard
         * (`ver != g_bpw_ver || total != g_bpw_total`) unless an advert has said which blob is coming: the advert
         * carries exactly what the chunk path needs — version, digest and total length — plus the master id for
         * ms_on_advert. (Chunks alone arrive, authenticate, and are discarded: only a group push's first chunk names its
         * blob, #175 — these go under ARQ, the advert resent until ACKed.) */
        if (!bpw_key_begin()) { g_bpw_pair_due++; return; }    /* not now: the try is not spent */
        g_bpw_upto = CTLB_UPTO_PAIR;                  /* the handover is part of pairing: the pairing ladder */
        if (bpw_advert_to(g_bpw_pair_peer) && bpw_push_to(g_bpw_pair_peer)) g_bpw_pair_push++;   /* the wizard shows it */
        else if (g_bpw_pair_peer && !g_bpw_pair_due) {    /* refused before the air (no clock / queue full): failed */
            g_bpw_ho_noclock = (uint8_t)(ctlm_enc_why() == CTLM_ENC_NOCLOCK);   /* the reason, uncounted */ bpw_ho_set(3); }
        g_bpw_upto = CTLB_UPTO_POLICY;
        bpw_key_end();
        return;
    }

    /* Send to Net (the Hop Plan page, `plan push`) — a user action, so above the Plan Advert gate and below the call/PA
     * guards. bpw_net_send keys it in the bracket. */
    if (g_bpw_net_due) { bpw_net_send(); return; }

    if (!g_bpw_auto) return;      /* everything below is the autonomous periodic advert */
    /* Note: the first call arms the deadline and transmits nothing. Without this, a radio that boots
     * with the setting persisted on would key during start-up — before anyone has looked at
     * it, and while the rest of boot is still settling. One interval of silence costs nothing;
     * an unexpected transmission at power-on is exactly the surprise this feature must not be. */
    if (!g_bpw_armed) { g_bpw_armed = 1u; g_bpw_next_ms = now_ms + BPW_ADVERT_MS; return; }

    /* A peer said its plan is older: send this radio's. This is the deferred half of the RX handler. */
    if (g_bpw_push_due && g_bpw_ho == 1) return;   /* a handover owns the ARQ: the push waits, still due */
    if (g_bpw_push_due) {
        g_bpw_push_due = 0u;
        if (!bpw_key_begin()) { g_bpw_push_due = 1u; return; }   /* not now: keep it due */
        /* to the advertiser, individually: this radio's advert first (it tells the peer which blob to expect),
         * then the chunks — all under ARQ, in order. */
        if (bpw_advert_to(g_bpw_push_to) && bpw_push_to(g_bpw_push_to)) ui_notify(UI_INFO, "FH PLAN PUSH TX");
        bpw_key_end();
        return;
    }
    if ((int32_t)(now_ms - g_bpw_next_ms) < 0) return;
    g_bpw_next_ms = now_ms + BPW_ADVERT_MS;
    if (!bpw_key_begin()) return;
    if (bpw_advert())
        ui_notify(UI_INFO, "FH PLAN ADVERT TX");   /* the user is told, every time it keys */
    bpw_key_end();
}

/* The setting's accessors. Functions, not the variable, because settings_apply.inc.c and
 * settings_store.inc.c are included earlier and only functions cross units here. */
static void bpw_set_auto(uint8_t on){
    g_bpw_auto = on ? 1u : 0u;
    g_bpw_armed = 0u; g_bpw_push_due = 0u;   /* re-arm: enabling must not key immediately either */
}
static uint32_t bpw_get_auto(void){ return g_bpw_auto; }

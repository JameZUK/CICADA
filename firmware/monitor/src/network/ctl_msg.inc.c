/* ctl_msg.inc.c — authenticate a reassembled control message, and the `ctl` console command.
 *
 * Note: must be included after ctl_burst_rx.inc.c (reassembly), ctl_burst_tx.inc.c (emission) and
 *   rtc_hop.inc.c (g_hseed, the shared root). Console thread (ctlm_deliver, `ctl`).
 *
 * ── This is the trust boundary
 * Everything below the transport moves bytes: the park does not know what a message is, and the
 * reassembler will happily hand up 96 bytes of noise. `aesfh_ctrl_open` is what makes a message
 * trusted — it verifies the CMAC under the shared root and rejects a replay. Nothing in this
 * firmware may act on a received control message that has not been through it.
 *
 * ── Two refusals that are security, not tidiness
 * 1. No seed, no open. An all-zero g_hseed means the radio is unpaired. Authenticating against a
 *    null key would "verify" anything an attacker built with the same null key, so an unpaired
 *    radio refuses every control message outright and counts it.
 * 2. No replay entry, no open. Replay protection is one window per sender (crypto-core replay_window.h), and the
 *    table is bounded. When it is full the message is refused, never accepted unprotected: accepting a message that
 *    cannot be replay-protected would turn a full table into a replay window, and a full table is exactly what an
 *    attacker can cause by sending from many indices. Refusing is the safe direction.
 *
 * ── Replay: one window per sender, for any number of senders
 * The control counter is one per radio across every type (ctl_seq.inc.c: max(prev + 1, clock x 2)), so the receiver
 * keeps one entry per sender — its index and the key it was learned under — with the highest counter seen and a
 * 128-counter window below it (64 s). The window is for the confirmed-data ARQ: it re-airs the SAME message (same
 * counter) up to 5 times, 7.5 s apart, while the sender's later messages carry higher counters. The verdicts:
 *   NEW    process it, ACK it (a late first copy of an earlier message inside the window is NEW)
 *   DUP    a re-air of a message already processed: ACK it again (its first ACK may have been lost), never process it
 *   STALE  below the window (or counter 0): refuse, no ACK — it may never have been processed here
 *   FULL   AESFH_RW_SENDERS senders under the current key already: refuse, no ACK. An entry of another key is reclaimed
 *          first; a current-key entry is never evicted (that would reopen its window). 24 senders x 28 B of RAM. */
#define MON_UNIT_CTLMSG 1
#include "txpower.h"   /* level names (ctl pwr) */
#include "kdf.h"      /* hkdf_sha256 (the replay table's key fingerprint) */
#include "replay_window.h"   /* aesfh_rw_accept: the per-sender window (crypto-core) */

#ifndef MON_UNIT_CTLBURSTRX
#error "ctl_msg.inc.c must be included AFTER ctl_burst_rx.inc.c"
#endif

static aesfh_rw_t g_ctlm_rw;            /* the replay table: one window per (sender index, key) */
static uint32_t g_ctlm_dup;             /* re-airs of a message already processed: ACKed again, not processed again */
/* Which check refused: an advert can be refused at the trust boundary while the next message (a chunk) authenticates,
 * and a bare `reject` cannot say whether that was the CMAC (wrong key / bytes) or the replay window (stale counter).
 * Split, plus the last replay refusal's (idx, type, counter, stored high-water). */
static uint32_t g_ctlm_rej_auth, g_ctlm_rej_replay, g_ctlm_rej_ctr, g_ctlm_rej_hw;
static uint32_t g_ctlm_rej_self;     /* this radio's own index reflected at it */
static uint32_t g_ctlm_rej_twin;     /* of those, from a peer sharing this radio's index (counter above its own) */
/* A CMAC failure is `auth`: wrong key, a foreign root, a forgery. (v1 split off `air`, a failure whose last block the
 * SCT had flagged; transport v2 (#146) checks every row's own CRC before a message is rebuilt, so damage on the air
 * becomes a lost row — counted by the transport's `rows:` line — never a refused message.) */
/* A length reject: shorter than HDR+TAG, or than its own header's plen (msg[8]) — blocks lost, or byte 8 hit on the
 * air. Counted in its own category, so a refused message can be attributed (air vs length). */
static uint32_t g_ctlm_rej_len;
static void ctlm_rej_len(void)
{
#ifndef CTLM_FAULT_LEN_UNCOUNTED     /* R-C3: a length reject in no category -> ctlmsghost FAILS */
    g_ctlm_rej_len++;
#endif
}
static uint32_t g_ctlm_rej_stale;          /* authentic but minted outside the freshness window */
/* Time sync is exempt from the freshness window, and only time sync. The window is judged on the receiver's clock, so a
 * radio whose clock was wiped (a stock-firmware flash can leave it years off) would refuse every reply and have every
 * request refused — locked out of the one mechanism that could fix its clock. A TIMEREQ/TIMERESP outside the window is
 * still CMAC-authentic; it is accepted without touching the replay high-water (a far-off counter would poison it), and
 * its freshness comes from elsewhere: a TIMERESP must echo this radio's request's nonce (aesfh_time_resp_check), a
 * TIMEREQ out of the window is answered at most once per TS_OOW_SERVE_MS (timesync_wire). */
static uint32_t g_ctlm_ts_oow;             /* time-sync messages accepted out of the window */
static uint8_t  g_ctlm_last_oow;           /* the last accepted message was one of those */
static uint32_t g_ctlm_last_ctr;           /* its authenticated counter = the sender's clock x AESFH_CTR_PER_SEC */
/* The net's clocks disagree — when that was last seen. Set whenever an authentic message arrives minted outside the
 * freshness window (a refused stale one, or a time-sync one let through above): its sender's clock and this radio's are
 * > the window apart, so every control message between them is being dropped on clock grounds, not radio grounds. Auto
 * Power (ping_wire) reads it so a missing reply is not taken as a weak signal. xch_now() ticks; g_ctlm_skew_any = ever
 * seen. */
static uint32_t g_ctlm_skew_tk; static uint8_t g_ctlm_skew_any;
static void ctlm_note_skew(void) { g_ctlm_skew_tk = xch_now(); g_ctlm_skew_any = 1; }
static int  ctlm_clock_skew_recent(uint32_t within_ms)
{ return g_ctlm_skew_any && (uint32_t)(xch_now() - g_ctlm_skew_tk) < within_ms; }
/* The last message refused on the CMAC, byte for byte, as handed to the trust boundary — with the transport's view of
 * it (its rows k, and whether parity rows rebuilt it): when one message is refused while another beside it
 * authenticates, the question is which bytes differ from what was signed. */
static uint8_t  g_ctlm_rejbuf[CTLB_RX_BUF], g_ctlm_rejlen, g_ctlm_rejk, g_ctlm_rejpar;
static uint8_t  g_ctlm_last_authentic;     /* the last ctlm_open passed the CMAC (fresh or replay-refused) */
static uint32_t g_ctlm_beacon_quieted;     /* pairing reply beacons ended early by an authenticated message */
static uint16_t g_ctlm_rej_idx; static uint8_t g_ctlm_rej_type;
static uint32_t g_ctlm_ok, g_ctlm_reject, g_ctlm_noseed, g_ctlm_nospace;
static uint8_t  g_ctlm_last_type;

/* Observability — capture the last message built (TX side, `ctl send`) and the last message
 * reassembled (RX side, ctlm_deliver) as raw bytes so `ctl` can print them. When a reassembled
 * message fails to authenticate (reject++) despite arriving complete (msgs>0), comparing the RX's
 * `rxbuf` against the sender's `txbuf` shows whether the delivered bytes differ from the transmitted
 * ones — i.e. a wire/framing/ordering fault vs a crypto/length bug (the host proves the open logic).
 * Bytes, never trusted: this is a diagnostic mirror, read only by the console. */
static uint8_t  g_ctlm_txbuf[CTLB_MAX_MSG]; static uint8_t g_ctlm_txlen;
static uint8_t  g_ctlm_rxbuf[CTLB_MAX_MSG]; static uint8_t g_ctlm_rxlen;

/* A window belongs to the key it was learned under. Keyed on the index alone, a new pairing root would inherit the
 * previous net's high-waters at the same index: a new initiator whose clock runs behind the old net's would have its
 * every advert / chunk refused as a replay, so it would commit a handover the joiner never got (a split pair), and its
 * TIMERESP would be refused too, so time sync could not close the gap. Each entry carries a fingerprint of the root it
 * was learned under (one-way: HKDF of the root, never the root). An entry of a key no longer in use is reclaimed when
 * the table is full: if that key comes back (a pairing undo, `hop seed stored`), its senders start again from the 2 h
 * freshness window, the same exposure a reboot has. */
static uint32_t ctlm_key_fp(void)
{
#ifndef CTLM_FAULT_REPLAY_KEYLESS     /* R-C3 */
    uint8_t fp[4];
    hkdf_sha256(0, 0, g_hseed, 32u, (const uint8_t *)"aesfh-replay", 12u, fp, sizeof fp);
    return (uint32_t)fp[0] | ((uint32_t)fp[1] << 8) | ((uint32_t)fp[2] << 16) | ((uint32_t)fp[3] << 24);
#else
    return 0u;
#endif
}

static int ctlm_seed_present(void)
{
    unsigned i; uint8_t any = 0;
    for (i = 0; i < 32u; i++) any = (uint8_t)(any | g_hseed[i]);
    return any != 0u;
}
/* An encrypted control message needs a set clock. Its CTR block is (type, idx, counter) under a key fixed by the root,
 * and the counter is max(prev+1, rtc x2) in RAM — so after a reboot with the RTC unset the counter restarts low and
 * re-mints values a previous boot already aired: the same keystream on two different payloads (CALL, NAME, CFG_*).
 * Receivers already refuse such a message as stale (the freshness window), so refusing to send it costs nothing that
 * worked — and stops the reuse on the air. Ping (authenticated, not encrypted) and time sync stay allowed: they are how
 * a clock gets fixed — a time-sync ask/reply carries its sender's name encrypted only when this gate says yes
 * (timesync_wire.inc.c tsw_me), and goes out plain without it otherwise. Same predicate encrypted voice uses. */
/* And an assigned index. The idx in that block is g_my_idx — this radio's net member index (a granted one, or in a net of
 * two its v3 role) — and the counter is clock-derived, so two radios on one index would mint the same (type, idx, counter)
 * in the same half-second under the net-wide key: a two-time pad, and one shared replay window. Two radios both
 * unassigned after a manual `hop seed` (the role defaults to 0) would; pairing assigns the roles (initiator 0, joiner 1)
 * before its plan push is keyed (bpw_service keys it later), a join grants a unique index, and encrypted voice already
 * refuses an unassigned role (v3lease_ready). */
static int v3lease_assigned(void);   /* v3lease_store.inc.c — included later in the amalgamation */
static uint8_t v3lease_role(void);   /* likewise */
static uint16_t nid_my_idx(uint16_t role);   /* net_ident.inc.c (later): the member index this radio holds for the key in use */
static uint32_t g_ctlm_enc_noclock, g_ctlm_enc_norole, g_ctlm_enc_exhausted, g_ctlm_enc_idx;
/* The reason, without counting: a caller labelling its failure must not ask ctlm_enc_ready() a second time (that would
 * count the refusal twice), and the reason tells an unset clock from an unassigned role. */
enum { CTLM_ENC_OK = 0, CTLM_ENC_NOSEED, CTLM_ENC_NOCLOCK, CTLM_ENC_NOROLE, CTLM_ENC_CTR_OUT, CTLM_ENC_IDX };
/* The gate takes the index actually sealed into the block: call messages carry the index their FSM was opened under,
 * so a check of the live g_my_idx would pass an END sealed under the old index after a role change (the two-time pad
 * again) and refuse one sealed under the right index after `call me`. idx = the sender index of this message. */
static int ctlm_enc_why_idx(uint16_t idx)
{
    if (!ctlm_seed_present()) return CTLM_ENC_NOSEED;
    if (!rtc_plausible())     return CTLM_ENC_NOCLOCK;
    if (!v3lease_assigned())  return CTLM_ENC_NOROLE;
    /* ...and the index sealed into the block is the one this radio holds (nid_my_idx: granted, or the role): `call me
     * <idx>` overrides g_my_idx, and two radios on the same idx mint the same (type, idx, counter) in the same half-second
     * — the same two-time pad, by override */
#ifndef CTLM_FAULT_IDX_OFF_ROLE     /* R-C3 */
    if (idx != nid_my_idx(v3lease_role())) return CTLM_ENC_IDX;   /* its own reason: the role is assigned */
#endif
    if (ctl_seq_exhausted())  return CTLM_ENC_CTR_OUT;   /* the next counter would repeat (ctl_seq.inc.c) */
    return CTLM_ENC_OK;
}
static int ctlm_enc_why(void) { return ctlm_enc_why_idx(g_my_idx); }
static int ctlm_enc_ready_idx(uint16_t idx)
{
    int w = ctlm_enc_why_idx(idx);
    if (w == CTLM_ENC_NOCLOCK) g_ctlm_enc_noclock++;
    else if (w == CTLM_ENC_NOROLE) g_ctlm_enc_norole++;
    else if (w == CTLM_ENC_CTR_OUT) g_ctlm_enc_exhausted++;
    else if (w == CTLM_ENC_IDX) g_ctlm_enc_idx++;
    return w == CTLM_ENC_OK;
}
static int ctlm_enc_ready(void) { return ctlm_enc_ready_idx(g_my_idx); }

/* The high-water of sender `idx` under key `kfp` — the diagnostic beside a replay refusal (`ctl`'s hw=), read from the
 * table, 0 when it holds no entry for that sender. */
static uint32_t ctlm_rw_hw(uint32_t kfp, uint16_t idx)
{
    for (unsigned i = 0; i < AESFH_RW_SENDERS; i++)
        if (g_ctlm_rw.e[i].used && g_ctlm_rw.e[i].kfp == kfp && g_ctlm_rw.e[i].idx == idx) return g_ctlm_rw.e[i].hw;
    return 0u;
}

/* Open a reassembled message. Returns 1 and fills the out params only if it is authentic, fresh and not yet processed.
 * One open (the CMAC, with no replay check inside it), then the sender's window judges the authenticated counter: the
 * window is per sender, so (idx, counter) are what it needs, and both come out of the verified header. */
static int ctlm_open(const uint8_t *msg, unsigned mlen,
                     uint8_t *type_out, uint16_t *idx_out, uint8_t *pay, uint8_t *plen)
{
    uint8_t t; uint16_t idx; uint32_t ctr; uint8_t p[64], pl;
    /* First, before any early return: it is the verdict on this message. Cleared after the no-seed and length checks,
     * a message refused there would keep the previous message's 1 and ctlm_deliver would ACK it. */
    g_ctlm_last_authentic = 0;
    if (!ctlm_seed_present()) { g_ctlm_noseed++; return 0; }
    /* Derive the real message length. The burst reassembler hands up whole blocks with the last one zero-padded (it
     * knows the block count from the header, not the byte length). aesfh_ctrl_open requires HDR+plen+TAG == mlen (else
     * the CMAC tag is at the wrong offset). plen lives at msg[8]; the real length is HDR+plen+TAG. plen is
     * attacker-controlled, but the CMAC still gates (a wrong plen just fails the tag) — it is only bounded to the
     * received buffer so aesfh_ctrl_open cannot read past it. */
    if (mlen < (unsigned)AESFH_CTRL_HDR + AESFH_CTRL_TAG) { g_ctlm_reject++; ctlm_rej_len(); return 0; }
    /* The snapshot keeps what was delivered, not the derived length: a pairing frame whose checksum failed falls
     * through to here, its msg[8] is not a control length, and a snapshot of the derived length would keep only its
     * first two blocks, so which block was corrupt could not be read. ctlm_deliver trims to HDR+plen+TAG before calling
     * here, so when the message is the reassembly buffer (which still holds every delivered block), snapshot all of it. */
    const unsigned delivered = (msg == g_ctlb_rx.buf && ctlb_rx_len(&g_ctlb_rx) > mlen) ? ctlb_rx_len(&g_ctlb_rx) : mlen;
    { unsigned real = (unsigned)AESFH_CTRL_HDR + msg[8] + (unsigned)AESFH_CTRL_TAG;
      if (real < (unsigned)AESFH_CTRL_HDR + AESFH_CTRL_TAG || real > mlen) { g_ctlm_reject++; ctlm_rej_len(); return 0; }
      mlen = real; }
    if (!aesfh_ctrl_open(msg, mlen, ckey(), &t, &idx, &ctr, p, &pl, 0)) {
        g_ctlm_reject++;                                          /* format / CMAC: wrong key or bytes */
        g_ctlm_rej_auth++;
        { unsigned i, n = delivered < CTLB_RX_BUF ? delivered : CTLB_RX_BUF;   /* snapshot the refused bytes (all of them) */
          for (i = 0; i < n; i++) g_ctlm_rejbuf[i] = msg[i];
          g_ctlm_rejlen = (uint8_t)n; g_ctlm_rejk = g_ctlb_rx.k; g_ctlm_rejpar = ctlb_rx_rebuilt(&g_ctlb_rx); }
        return 0; }
    g_ctlm_last_authentic = 1;                                 /* passed the CMAC — a replay is still authentic */
    /* Freshness — the receiver's half of the time-based counter. A radio that rebooted has an empty high-water table,
     * so without this it would accept an old capture replayed at it. An authentic-but-stale message owes no ACK: a
     * replay is ACKed because its first copy was processed; a stale message was never processed here, so its ACK would
     * tell the sender "delivered" for nothing (a joiner whose clock is > 2 h off would ACK every chunk of a pairing
     * handover it refused, and the initiator would commit: a split pair). Like nospace, it owes no ACK. Time sync is
     * exempt below, and is what repairs the clock. */
    /* This radio's own index, reflected: with indices assigned (one per member) an authentic message under g_my_idx can
     * only be one of its own re-aired at it. It is dropped here, before it takes a replay entry (it would hold one for
     * good) or reaches any handler — a reflected PING would key a PONG to itself, its own PONG would echo its nonce and
     * list it as a responding peer (feeding Auto Power's weakest-peer rule), a reflected TIMEREQ would be answered.
     * Unassigned, every radio legitimately seals under index 0, so the drop is off. No ACK: never processed. */
#ifndef CTLM_FAULT_SELF_INDEX_ACCEPTED     /* R-C3 */
    if (v3lease_assigned() && idx == g_my_idx) {
        g_ctlm_reject++; g_ctlm_rej_self++; g_ctlm_last_authentic = 0;
        /* A counter above the last one this radio minted cannot be its own reflected — a peer shares its index (a manual
         * seed, a failed role write). The drop stands (the safe direction) but is said, once: silently it would cut that
         * peer off (no Radio Check reply, no time sync, nothing on the glass) */
#ifndef CTLM_FAULT_TWIN_SILENT     /* R-C3 */
        if (ctr > ctl_seq_last()) { g_ctlm_rej_twin++;
            if (g_ctlm_rej_twin == 1u) ui_notify(UI_WARN, "PEER SHARES OUR INDEX"); }
#endif
        return 0; }
#endif
    g_ctlm_last_oow = 0; g_ctlm_last_ctr = ctr;
    if (!aesfh_ctrl_counter_fresh(ctr, rtc_read(), AESFH_CTR_FRESH_S)) {
        if (t == AESFH_CT_TIMEREQ || t == AESFH_CT_TIMERESP) {        /* see g_ctlm_ts_oow */
            *type_out = t; *idx_out = idx; *plen = pl;
            for (unsigned i = 0; i < pl && i < 64u; i++) pay[i] = p[i];
            g_ctlm_ok++; g_ctlm_last_type = t; g_ctlm_ts_oow++; g_ctlm_last_oow = 1; ctlm_note_skew();
            return 1; }
        g_ctlm_reject++; g_ctlm_rej_stale++; ctlm_note_skew();
        g_ctlm_rej_idx = idx; g_ctlm_rej_type = t; g_ctlm_rej_ctr = ctr; g_ctlm_rej_hw = 0;
        g_ctlm_last_authentic = 0;                             /* never processed: no ACK */
        return 0; }
    { const uint32_t kfp = ctlm_key_fp();
      const int v = aesfh_rw_accept(&g_ctlm_rw, kfp, idx, ctr);
      /* cannot replay-protect => refuse, and owe no ACK: authentic, but never processed — an ACK tells the sender it was
       * delivered */
      if (v == AESFH_RW_FULL) { g_ctlm_nospace++; g_ctlm_last_authentic = 0; return 0; }
      /* a re-air of a message this radio processed (the ARQ's resend, same bytes): ACKed again — the first ACK may be
       * what was lost — and not processed again. Not a refusal: it is the transport's own repeat. */
      if (v == AESFH_RW_DUP) { g_ctlm_dup++; g_ctlm_rej_type = t; return 0; }
      if (v != AESFH_RW_NEW) {                                 /* STALE: below the window — it may never have been seen */
          g_ctlm_reject++; g_ctlm_rej_replay++;
          g_ctlm_rej_idx = idx; g_ctlm_rej_type = t; g_ctlm_rej_ctr = ctr; g_ctlm_rej_hw = ctlm_rw_hw(kfp, idx);
          g_ctlm_last_authentic = 0;                           /* no ACK */
          return 0; } }
    *type_out = t; *idx_out = idx; *plen = pl;
    for (unsigned i = 0; i < pl && i < 64u; i++) pay[i] = p[i];
    g_ctlm_ok++; g_ctlm_last_type = t;
    return 1;
}

/* Pairing forks off before the trust boundary, and must: a pairing frame carries public SPAKE2
 * elements and cannot be authenticated under a root that does not exist yet. Defined in
 * pair_wire.inc.c, which the amalgamation includes after this file (the cbstash_push precedent). */
static int pair_rx_frame(const uint8_t *buf, unsigned len, uint32_t now_ms);
static void pair_peer_proved(uint32_t src);   /* pair_wire.inc.c: an authentic message from the peer = its proof */
static int  pair_msg_proves(void);            /* pair_wire.inc.c: 0 while a join's joiner has not opened its CONFIRM */

/* Called from the console thread (wait_key's idle loop and dmr_listen) after ctlb_service() reports a complete message.
 * Returns 1 if it was authentic, and dispatches it to the feature handlers. */
/* call_wire.inc.c is included later (it needs tones/ui/ctl_burst_tx); a forward-declared
 * function is the only way to reach it from here. */
static int call_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen);
static int tsw_rx_ctl (uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen);
static int bpw_rx_ctl (uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen);
static int bpw_pair_withholds(uint8_t type);   /* bandplan_wire.inc.c: a refused handover's replay owes no ACK */
static int png_rx_ctl (uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen);   /* Radio Check */
static void png_cmd(int argc, char *argv[]);                                                    /* Radio Check console */
static int echo_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen);   /* echo_wire.inc.c: the range test */
static void echo_cmd(int argc, char *argv[]);                                                   /* the range test console */
static void ctlb_bulk_cmd(int argc, char *argv[]);                                              /* `ctl bulk` (ctl_bulk.inc.c) */
/* the delivered message's RSSI (raw 0x1b), latched per burst by ctlb_rx_route77 and taken here. */
static uint16_t g_ctlm_rssi;

static int ctlm_deliver(void)
{
    uint8_t type, pay[64], plen; uint16_t idx;
    unsigned len = ctlb_rx_len(&g_ctlb_rx);
    /* this message's signal, then start the next. Scored as the peak read across its bursts (rssi_trace_freeze,
     * mode_dmr.inc.c) — the arrival latch is only the fallback when no read fell inside. */
    g_ctlm_rssi = rssi_trace_freeze(g_ctlb_rx_rssi); g_ctlb_rx_rssi = 0;
    /* mirror the reassembled bytes for `ctl` before anything consumes them, so a reject is
     * diagnosable against the sender's txbuf. */
    { unsigned i, n = len < CTLB_MAX_MSG ? len : CTLB_MAX_MSG;
      for (i = 0; i < n; i++) { g_ctlm_rxbuf[i] = g_ctlb_rx.buf[i]; }
      g_ctlm_rxlen = (uint8_t)n; }
    /* ⓘ g_menu_ms is the 1 ms tick counter (menu_render.inc.c happens to own it) — one counter, not
     * a second one invented here. */
    /* the receive log (#145): this message, and below what delivery made of it */
    const unsigned rk = rxo_msg(g_ctlb_rx.buf, len, g_ctlb_rx.src, g_ctlb_rx.k, ctlb_rx_rebuilt(&g_ctlb_rx), g_ctlb_rx_hdr_tk,
                               g_ctlb_rx.how);
    if (pair_rx_frame(g_ctlb_rx.buf, len, xch_now())) { rxo_verdict(rk, RXO_V_PAIR); ctlb_resp_decide(0); return 1; }   /* pairing: unauthenticated by design (group — no ACK) */

    /* Trim the transport's padding here, where `len` is. ctlm_open() derives the real length from msg[8] into a local
     * copy, but every handler below is handed `len` and re-opens the raw buffer itself (aesfh_ctrl_open requires
     * HDR + plen + TAG == mlen). Untrimmed, the trust boundary would open a message and the feature handlers —
     * NAME_ADVERT, CALL, time sync, the band plan — would reject the same bytes whenever the true length is not a
     * multiple of CTLB_CONF_PAY (10): true = 9 + plen + 8, so a handler would open it only if plen ≡ 3 (mod 10). (A
     * 10-byte plan blob gives plen 17, true length 34, delivered 40: rejected every time.)
     * After pair_rx_frame, never before: pairing frames are a fixed length and their byte 8 is not a control-message
     * length (pair_wire.inc.c: passing the delivered length would reject every real frame). */
    { unsigned tlen = (unsigned)AESFH_CTRL_HDR + g_ctlb_rx.buf[8] + (unsigned)AESFH_CTRL_TAG;
      if (tlen >= (unsigned)AESFH_CTRL_HDR + (unsigned)AESFH_CTRL_TAG && tlen <= len) len = tlen; }
      /* Bounds both ways: a tlen longer than what arrived is a lie (or a truncated delivery) and is left alone so the
       * opener rejects it — trimming is only ever allowed to shrink. */

    if (!ctlm_open(g_ctlb_rx.buf, len, &type, &idx, pay, &plen)) {
        rxo_verdict(rk, RXO_V_REFUSED);
        ctlb_resp_decide(g_ctlm_last_authentic);
        /* A duplicate (an ARQ resend: same bytes) owes its ACK because its first copy was processed — unless that copy was
         * a pairing handover this radio refused, whose ACK was taken back. g_ctlm_rej_type is the duplicate's type (set by
         * ctlm_open's DUP verdict). The only authentic refusal left here is a DUP: stale, nospace, the own index and the
         * freshness window all clear last_authentic. */
        if (g_ctlm_last_authentic && bpw_pair_withholds(g_ctlm_rej_type)) ctlb_resp_refuse();
        return 0; }
    rxo_verdict(rk, RXO_V_OK);
    ctlb_resp_decide(1);                   /* ACK only what authenticated */
    /* A fresh authentic message ends this radio's pairing reply beacon. It proves the peer holds the new root, i.e. it
     * caught the REPLY — so further reply airings only key this radio deaf while the peer's handover (the advert, the
     * chunks) is on the air. The beacon exists because there is otherwise no way to know it was heard; now there is.
     * Only the peer can get here: with two roles an own-index message is dropped at ctlm_open's trust boundary;
     * unassigned, both radios share index 0 and it is the peer — one rule, every consumer.
     * Not a JOIN's reply: the joiner holds the inviter's root only once its CONFIRM has opened (pair_msg_proves), and
     * until then an authentic message is under its previous key, from another net. */
    if (xch_busy(XCH_PAIR_REPLY) && pair_msg_proves()) { xch_cancel(XCH_PAIR_REPLY); g_ctlm_beacon_quieted++; }
    /* The same evidence finishes a pairing's key confirmation: the peer opened nothing of this radio's, but it sealed
     * this under the root just derived, so it holds that root. The joiner counts it as the initiator's proof (in
     * case the CONFIRM frame itself was lost) — only while it is waiting for one, and only from the radio it paired. */
    pair_peer_proved(g_ctlb_rx.src);
    /* Dispatch. Each handler claims its own types and returns 1, so the generic notice below is not also emitted for
     * them; pairing is handled above, before the trust boundary, by design. An authentic message nobody handles is
     * still counted and named, never silently swallowed.
     * Every authenticated message is evidence its sender is on the air — a CALL_ACK proves presence exactly as well as
     * a presence beacon does. So the roster is fed here, once, for all types, rather than in each handler where it
     * would be forgotten for the next one. */
    pb_note_heard(idx, g_ctlm_rssi);                   /* the message's own signal, not a live read */
    if (pb_rx_ctl  (type, idx, g_ctlb_rx.buf, len)) return 1;   /* NAME_ADVERT */
    if (call_rx_ctl(type, idx, g_ctlb_rx.buf, len)) return 1;
    if (tsw_rx_ctl (type, idx, g_ctlb_rx.buf, len)) return 1;   /* TIMEREQ/TIMERESP */
    if (bpw_rx_ctl (type, idx, g_ctlb_rx.buf, len)) return 1;   /* CFG_ADVERT/CFG_CHUNK */
    if (png_rx_ctl (type, idx, g_ctlb_rx.buf, len)) return 1;   /* PING/PONG (Radio Check) */
    if (echo_rx_ctl(type, idx, g_ctlb_rx.buf, len)) return 1;   /* ECHO_REQ/ECHO_RPT (the range test) */
    { char b[UI_MSG_MAX + 1]; char *q = b; const char *pre = "CTL RX T";
      while (*pre) *q++ = *pre++;
      q = ui_u32(q, type); *q++ = ' ';
      q = ui_u32(q, idx); *q = 0;
      ui_notify(UI_INFO, b); }
    return 1;
}

/* A radio still on transport v1 (v1.2.0 or earlier) was heard (#146 S4). Its control and pairing traffic can never be
 * read here — the reassembler counts its headers `oldver=` and decodes nothing (ctlb_v2_rx_header) — and a net updates
 * together, so this is how the operator learns that one radio did not. Said on the panel (a warning banner, with its
 * tone) and on the console when the count has moved, at most once per CTLM_OLDVER_NOTE_MS: an old radio keeps airing
 * its time sync and presence, and a beep at each of them would be intolerable. The count it was said at is kept only
 * when it is said, so a move inside the quiet window is said when the window ends. The pairing wizard names it too, on
 * a give-up (PWZF_OLDVER). Idle tick only (main.c): it prints and posts a banner, which the delivery path must not. */
#define CTLM_OLDVER_NOTE_MS 600000u
static uint16_t g_ctlm_oldver_said;      /* n_oldver when it was last said */
static uint32_t g_ctlm_oldver_tk;        /* when (xch_now); 0 = never said */
static void ctlm_oldver_service(void)
{
    const uint16_t n = g_ctlb_rx.n_oldver;
    const uint32_t now = xch_now();
    if (n == g_ctlm_oldver_said) return;
    if (g_ctlm_oldver_tk && (uint32_t)(now - g_ctlm_oldver_tk) < CTLM_OLDVER_NOTE_MS) return;
    g_ctlm_oldver_said = n; g_ctlm_oldver_tk = now ? now : 1u;
    ui_notify(UI_WARN, "OLD RADIO: NEEDS UPDATE");
    puts_("\n  [ctl: a radio on an earlier version was heard (oldver="); putdec((int)n);
    puts_("): its messages cannot be read - update it]\n");
}

/* ── `ctl` ───────────────────────────────────────────────────────────────────────────────────── */
/* The receive log (#145, ctl_burst_rx.inc.c), oldest first: how long ago each entry began (s), then
 *   OVER  a received over: its length, every 0x77 burst the chip passed up (lc), of them refused for their slot, data
 *         headers / blocks that reached the router, taken by the bulk park, flagged failed by the chip, lost at the full
 *         stash; carrier (cc) and carrier-lost (cl) events
 *   MSG   a completed message: its first byte (the type), length, the sender's low byte, its rows, par=1 when parity rows rebuilt it, what
 *         delivery made of it (pair = a pairing frame, ok = authentic, refused), and its header-to-delivery delay
 *   LOST  a message a new header replaced half-built: rows held / its k, the sender's low byte (`seen` is 0 since v2)
 *   TX    this radio's own data over: its length, type, bursts aired / wanted, key, un-key and re-arm times
 * The over still being received, if any, is printed last as "open". `ctl rxlog` and `pair` print it. */
static void rxo_put_s(uint32_t ms) { putdec((int)(ms / 1000u)); putc_('.'); { uint32_t c = ms % 1000u / 10u; if (c < 10u) putc_('0'); putdec((int)c); } }
static void rxo_put_over(const uint8_t *v)
{
    static const char *const nm[RXO_T_N] = { "lc", "slot", "hdr", "blk", "bulk", "flag", "drop", "cc", "cl" };
    unsigned i;
    puts_("OVER "); rxo_put_s((uint32_t)v[0] * 64u); puts_("s");
    for (i = 0; i < RXO_T_N; i++) { putc_(' '); puts_(nm[i]); putc_('='); putdec(v[1u + i]); }
}
static void rxo_print(void)
{
    static const char *const vd[] = { "-", "pair", "ok", "refused" };
    const uint16_t now = (uint16_t)(k_ticks >> 6);
    const unsigned n = g_rxo_n < RXO_N ? g_rxo_n : RXO_N;
    unsigned i;
    puts_("rx log: "); putdec((int)g_rxo_n); puts_(" entries, ");
    puts_(rxo_on() ? "recording" : "held (a pairing ended)"); putc_('\n');
    for (i = 0; i < n; i++) {
        const rxo_ent *e = &g_rxo[(uint16_t)(g_rxo_n - n + i) % RXO_N];
        const uint8_t *v = e->v;
        puts_("  -"); rxo_put_s((uint32_t)(uint16_t)(now - e->t) * 64u); putc_(' ');
        if (e->ev == RXO_OVER) rxo_put_over(v);
        else if (e->ev == RXO_MSG) {
            puts_("MSG type="); puthex(v[0], 2); puts_(" len="); putdec(v[1]); puts_(" src="); puthex(v[2], 2);
            puts_(" rows="); putdec(v[3]); puts_(" par="); putdec(v[4]);
            puts_(" -> "); puts_(v[5] < sizeof vd / sizeof vd[0] ? vd[v[5]] : "?");
            puts_(" hdr+"); rxo_put_s((uint32_t)v[6] * 64u); putc_('s');
            /* #165: no header of it was heard — its rows were placed by an expectation (the time is from its first
             * row), or it is a retry of the message just delivered */
            if (v[7] == CTLB_V2_NOHDR) puts_(" nohdr"); else if (v[7] == CTLB_V2_AGAIN) puts_(" again");
            else if (v[7] == CTLB_V2_PRE) puts_(" pre");                 /* #172: named by its preambles */
        } else if (e->ev == RXO_LOST) {
            puts_("LOST got="); putdec(v[0]); putc_('/'); putdec(v[1]); puts_(" src="); puthex(v[2], 2);
            puts_(" seen="); puthex((uint32_t)v[3] | ((uint32_t)v[4] << 8), 4);
        } else if (e->ev == RXO_TX) {
            puts_("TX "); rxo_put_s((uint32_t)v[0] * 64u); puts_("s type="); puthex(v[1], 2);
            puts_(" bursts="); putdec(v[2]); putc_('/'); putdec(v[3]);
            puts_(" key="); putdec(v[4] * 8); puts_("ms unkey="); putdec(v[5] * 8); puts_("ms rearm="); putdec(v[6] * 8); puts_("ms");
        } else puts_("?");
        putc_('\n');
    }
    if (g_rxo_cur.open) {
        uint8_t v[1u + RXO_T_N]; unsigned k;
        v[0] = rxo_sat((uint32_t)(g_rxo_cur.last - g_rxo_cur.t0) >> 6);
        for (k = 0; k < RXO_T_N; k++) v[1u + k] = g_rxo_cur.c[k];
        puts_("  -"); rxo_put_s((uint32_t)(uint16_t)(now - (uint16_t)(g_rxo_cur.t0 >> 6)) * 64u); puts_(" (open) ");
        rxo_put_over(v); putc_('\n');
    }
}

static void cmd_ctl(int argc, char *argv[])
{
    const char *s = argc > 1 ? argv[1] : "";
    if (streq(s, "ping")) { png_cmd(argc, argv); return; }   /* Radio Check — keys the PA */
    if (streq(s, "echo")) { echo_cmd(argc, argv); return; }  /* the range test — `go` / `replay` key the PA */
    if (streq(s, "xch"))  { xch_report(); return; }          /* every control exchange's job + counters */
    if (streq(s, "bulk")) { ctlb_bulk_cmd(argc, argv); return; }   /* the bulk transport's measurement — `tx` keys the PA */
    /* `ctl rssi`: the last delivered control message's RSSI sampling — every 0x1B read (src 1 = 10 ms RX
     * poll, 2 = service tick) and every burst arrival, ms relative to its first burst, raw 0x1B high byte. */
    if (streq(s, "rssi")) { rssi_trace_print(); return; }   /* the RSSI sampling trace (mode_dmr.inc.c) */
    if (streq(s, "rxlog")) {                                /* the receive log (#145): each over and message, and our own overs */
        if (argc > 2 && streq(argv[2], "reset")) { rxo_reset(); puts_("rx log: reset, recording\n"); return; }
        rxo_print(); return; }
    /* `ctl pwr [auto|vlow|low|mid|high|turbo]` — the data-burst power policy (ctl_burst_tx.inc.c). AUTO =
     * Very Low first, one level up per retry; broadcasts at Low; replies mirror; a fixed level holds
     * every data burst there. Pairing rides its own ladder (fractions of Very Low) whatever this says. Level names: txpower.h. */
    if (streq(s, "pwr")) {
        if (argc > 2) {
            uint8_t v = streq(argv[2], "auto") ? 0u : pwr_parse(argv[2]);
            if (v == 0xFFu) { puts_("usage: ctl pwr [auto|vlow|low|mid|high|turbo]\n"); return; }
            g_ctlb_pwr = streq(argv[2], "auto") ? CTLB_PWR_AUTO : (uint8_t)(v + 1u);
        }
        puts_("ctl pwr = "); puts_(g_ctlb_pwr ? PWR_NAME[ctlb_level_for(0)] : "auto");
        puts_(g_ctlb_pwr ? " (FIXED: every data burst at this level, no ramp; pairing keeps its own ladder below Very Low)\n"
                         : " (AUTO: Very Low first, one level up per retry; broadcasts at Low; replies mirror;"
                           " pairing on its own ladder below Very Low)\n");
        return;
    }
    if (streq(s, "send") && argc > 2) {
        /* Warning: this keys the PA. A real, authenticated control message goes on the air. */
        int o = 1; uint32_t n = parse_num(argv[2], &o);        /* HEX by default (parse_num) */
        uint8_t payload[32], msg[AESFH_CTRL_MAX];
        size_t mlen;
        if (!o || n == 0u || n > sizeof payload) { puts_("usage: ctl send <paylen hex, 1..20> [dst DECIMAL dmrid]\n"); return; }
        if (!ctlm_seed_present()) { puts_("no seed — run `pair` or `hop seed` first\n"); return; }
        /* the dst and the ARQ owner are judged before a counter is minted and KEYING is printed */
        uint32_t dst = 0;
        if (argc > 3) {
            dst = parse_dec(argv[3], 0);
            if (!dst || dst > 0xFFFFFFu) { puts_("ctl send: dst must be a DECIMAL 24-bit dmrid — nothing keyed\n"); return; }
            if (g_ctlb_arq_excl) { puts_("ctl send: REFUSED — a pairing handover owns the ARQ; nothing keyed\n"); return; }
        }
        for (uint32_t i = 0; i < n; i++) payload[i] = (uint8_t)(0xC0u + i);
        mlen = aesfh_ctrl_build(msg, ckey(), AESFH_CT_PRESENCE, g_my_idx, ctl_next_seq(),
                                payload, (uint8_t)n, 0);
        if (!mlen || mlen > CTLB_MAX_MSG) { puts_("build failed / too long\n"); return; }
        /* mirror what is about to be transmitted, so the RX's rxbuf can be diffed against it. */
        { unsigned i; for (i = 0; i < mlen; i++) { g_ctlm_txbuf[i] = msg[i]; }
          g_ctlm_txlen = (uint8_t)mlen; }
        puts_("ctl send: "); putdec((int)mlen); puts_(" B in ");
        putdec((int)ctlb_blocks_for((unsigned)mlen)); puts_(" block(s) — KEYING\n");
        /* With a decimal dst (the peer's `dmrid`): an individual confirmed send under stock's ARQ —
         * the receiver ACKs, and ctlb_arq_service() resends every 7.5 s up to 5 attempts. Without one: the
         * group send (stock gives a group send no retry). `ctl` shows the ARQ outcome. */
        if (argc > 3) {
            if (ctlb_send_arq(msg, (unsigned)mlen, dst)) puts_("ctl send: OK (individual, ARQ armed)\n");
            else                                          puts_("ctl send: FAILED (ARQ armed — it will resend)\n");
            return;
        }
        if (ctlb_tx_message(msg, (unsigned)mlen, g_dmr_tg, g_dmr_id, 1)) puts_("ctl send: OK\n");
        else                                                             puts_("ctl send: FAILED\n");
        return;
    }
    puts_("ctl: rx ok="); putdec((int)g_ctlm_ok);
    puts_(" reject=");    putdec((int)g_ctlm_reject);
    puts_(" (auth=");     putdec((int)g_ctlm_rej_auth);
    puts_(" len=");       putdec((int)g_ctlm_rej_len);     /* shorter than its header says (blocks lost / byte 8 hit) */
    puts_(" replay=");    putdec((int)g_ctlm_rej_replay);   /* below its sender's window (STALE): no ACK */
    puts_(" self=");      putdec((int)g_ctlm_rej_self);
    puts_(" twin=");      putdec((int)g_ctlm_rej_twin);
    puts_(" reclaimed="); putdec((int)g_ctlm_rw.reclaimed);   /* replay entries taken back from a key not in use */
    puts_(" stale=");     putdec(g_ctlm_rej_stale);   /* outside the freshness window */
    puts_(" last idx="); putdec((int)g_ctlm_rej_idx); puts_(" T="); putdec((int)g_ctlm_rej_type);
    puts_(" ctr=");       putdec((int)g_ctlm_rej_ctr); puts_(" hw="); putdec((int)g_ctlm_rej_hw); puts_(")");
    puts_(" ts-oow=");    putdec(g_ctlm_ts_oow);      /* time sync accepted outside the window (not a reject) */
    puts_(" dup=");       putdec(g_ctlm_dup);         /* re-airs of a processed message: ACKed, not processed (not a reject) */
    puts_(" noseed=");    putdec((int)g_ctlm_noseed);
    puts_(" nospace=");   putdec((int)g_ctlm_nospace);
    puts_(" enc-noclock="); putdec((int)g_ctlm_enc_noclock);   /* encrypted sends refused: clock not set */
    puts_(" enc-norole="); putdec((int)g_ctlm_enc_norole);     /* encrypted sends refused: v3 role unassigned */
    puts_(" enc-idx="); putdec((int)g_ctlm_enc_idx);           /* ...or sealed under an index that is not this radio's */
    puts_(" enc-ctr-out="); putdec((int)g_ctlm_enc_exhausted); /* encrypted sends refused: counter exhausted */
    puts_(" lastT=");     putdec((int)g_ctlm_last_type);
    puts_("\n  burst: parked=");  putdec((int)g_cbstash_push_n);
    puts_(" drop=");      putdec((int)g_cbstash_drop);
    puts_(" trunc=");     putdec((int)g_cbstash_trunc);
    puts_(" notours=");   putdec((int)g_ctlb_rx_notours);
    puts_(" msgs=");      putdec((int)g_ctlb_rx_msgs);
    /* Transport v2's own view (#146): rows kept (their CRC checked), refused (damaged, or another message's), already
     * held, arriving with no message held (its header lost), the SCT's CRC-32 block; messages decoded, rebuilt from
     * parity rows, failed, part-built ones replaced; headers, a retry's headers, and v1 control headers heard from a
     * radio not yet updated; the rows held now of the message's k. */
    puts_("\n  rows: ok="); putdec((int)g_ctlb_rx.n_row);
    puts_(" bad=");     putdec((int)g_ctlb_rx.n_bad);
    puts_(" dup=");     putdec((int)g_ctlb_rx.n_dup);
    puts_(" stray=");   putdec((int)g_ctlb_rx.n_stray);
    puts_(" tail=");    putdec((int)g_ctlb_rx.n_tail);
    puts_(" | msgs: done="); putdec((int)g_ctlb_rx.n_done);
    puts_(" rebuilt="); putdec((int)g_ctlb_rx.n_rebuilt);
    puts_(" fail=");    putdec((int)g_ctlb_rx.n_fail);
    puts_(" lost=");    putdec((int)g_ctlb_rx.n_lost);
    puts_(" | hdrs=");  putdec((int)g_ctlb_rx.n_hdr);
    puts_(" retry=");   putdec((int)g_ctlb_rx.n_retry);
    puts_(" oldver=");  putdec((int)g_ctlb_rx.n_oldver);
    puts_(" held=");    putdec((int)g_ctlb_rx.held); putc_('/'); putdec((int)g_ctlb_rx.k);
    puts_(" hdrflag="); putdec(g_ctlb_rx_hdr_flagged);  /* headers refused for FP bit 6 (as stock) */
    puts_(" oldver-said="); putdec((int)g_ctlm_oldver_said);   /* #154: the oldver= count the notice last said */
    /* S3: the second slot — rows placed on the shelf (a shelved message, or the CONFIRM a joiner expects), messages
     * brought back from it, part-built messages put on it; and rows of a message already delivered (not strays) */
    puts_(" | shelf: rows="); putdec((int)g_ctlb_rx.n_shelf);
    puts_(" back=");    putdec((int)g_ctlb_rx.n_swap);
    puts_(" put=");     putdec((int)g_ctlb_rx.n_shelved);
    puts_(" late=");    putdec((int)g_ctlb_rx.n_late);
    /* #165: messages opened with no header — by a row of the peer a joiner waits on; by a later airing's row of the
     * message just delivered (a retry whose header was lost) */
    puts_(" nohdr=");   putdec((int)g_ctlb_rx.n_nohdr);
    puts_(" again=");   putdec((int)g_ctlb_rx.n_again);
    puts_(" pre=");     putdec((int)g_ctlb_rx.n_pre);      /* #172: opened by the sender its over's preambles named */
    /* The diagnostic mirror: txbuf = last message this radio built (`ctl send`), rxbuf = last
     * message it reassembled. On the receiver a reject with msgs>0 means rxbuf != the sender's txbuf;
     * diff the two hex dumps to see wire/framing/ordering corruption vs a byte-exact delivery. */
    /* the last CMAC-refused message: its bytes + the reassembly's want/seen (diff vs the sender's txbuf) */
    puts_("\n  rejbuf["); putdec((int)g_ctlm_rejlen); puts_("] k="); putdec((int)g_ctlm_rejk);
    puts_(" par="); putdec((int)g_ctlm_rejpar); puts_(":");   /* par=1: parity rows rebuilt it */
    for (uint8_t i = 0; i < g_ctlm_rejlen; i++) { putc_(' '); puthex(g_ctlm_rejbuf[i], 2); }
    puts_("\n  txbuf["); putdec((int)g_ctlm_txlen); puts_("]:");
    for (uint8_t i = 0; i < g_ctlm_txlen; i++) { putc_(' '); puthex(g_ctlm_txbuf[i], 2); }
    puts_("\n  rxbuf["); putdec((int)g_ctlm_rxlen); puts_("]:");
    for (uint8_t i = 0; i < g_ctlm_rxlen; i++) { putc_(' '); puthex(g_ctlm_rxbuf[i], 2); }
    puts_("\n  tx: msgs="); putdec((int)g_ctlb_tx_msgs);
    puts_(" bursts=");    putdec((int)g_ctlb_tx_bursts);
    puts_(" naks=");      putdec((int)g_ctlb_tx_naks);
    puts_(" aborts=");    putdec((int)g_ctlb_tx_aborts);
    puts_(" refused=");   putdec((int)g_ctlb_tx_refused);
    puts_(" mode-deferred="); putdec((int)g_ctlb_bracket_mode_deferred);   /* bracketed overs held outside DMR */
    puts_(" ptt-held="); putdec((int)g_ctlb_ptt_held);                      /* presses a control over waited behind */
    puts_(" rx-held="); putdec(g_ctlb_rxheld);                  /* bracketed overs held off an open received call (voice or data) */
    puts_(" rx-held-expired="); putdec(g_ctlb_rxheld_expired);  /* ...of which keyed at the bound: a lost end of call */
    puts_(" burst-held="); putdec(g_ctlb_burstheld);            /* runs of received data bursts a keyer waited out (#138) */
    puts_(" burst-held-expired="); putdec(g_ctlb_burstheld_expired);   /* ...of which keyed at the bound: a stuck channel */
    puts_(" ack-held="); putdec(g_ctlb_ackheld);                /* ARQ tries whose ACK window held another keyer (#168) */
    puts_(" sct-rdy43="); putdec((int)g_sct_rdy43);      /* inbound `20 43` = the SCT's ready-for-next */
    puts_(" sct-in43-other="); putdec((int)g_sct_in43_other);   /* any other TYPE of inbound 0x43 (05 43 05 = refused) */
    /* Stock's confirmed-data ARQ. SENDER: sent/acked/resends/failed + the live slot (left = attempts
     * remaining, due = ms until the next resend). RECEIVER: due = Responses owed, tx = aired, rx = arrived;
     * notours = a Response/ACK-owed not addressed to this radio; other = a Response that ended nothing. */
    puts_("\n  arq: sent="); putdec((int)g_ctlb_arq_sent);
    puts_(" acked=");     putdec((int)g_ctlb_arq_acked);
    puts_(" resends=");   putdec((int)g_ctlb_arq_resends);
    puts_(" failed=");    putdec((int)g_ctlb_arq_failed);
    puts_(" pending=");   putdec((int)g_ctlb_arq.active);
    puts_(" left=");      putdec((int)g_ctlb_arq.left);
    puts_(" ho-refused="); putdec(g_ctlb_arq_excl_refused);   /* sends refused while a plan handover owned the ARQ */
    puts_(" first-unkeyed="); putdec((int)g_ctlb_arq_first_fail);   /* accepted, first key failed, resent by the ARQ */
    puts_("  resp: due="); putdec((int)g_ctlb_resp_due_n);
    puts_(" tx=");        putdec((int)g_ctlb_resp_tx);
    puts_(" rx=");        putdec((int)g_ctlb_resp_rx);
    puts_(" lost=");      putdec((int)g_ctlb_resp_lost);   /* arrived with the Response queue full */
    puts_(" notours=");   putdec((int)g_ctlb_resp_notours);
    puts_(" other=");     putdec((int)g_ctlb_resp_other);
    puts_(" withheld=");  putdec((int)g_ctlb_resp_withheld);   /* ACKs not sent: the message failed its CMAC */
    puts_(" refused=");   putdec((int)g_ctlb_resp_refused);    /* authentic, but the handler refused it: no ACK */
    puts_(" expired=");   putdec((int)g_ctlb_resp_expired);    /* owed, no end of call within the sender's budget */
    puts_(" quieted=");   putdec((int)g_ctlm_beacon_quieted);   /* reply beacons ended by an authentic message */
    puts_(" q=");         putdec((int)g_ctlb_arq_qn);          /* messages waiting behind the one under ARQ */
    puts_(" qfull=");     putdec((int)g_ctlb_arq_qfull);
    /* The ARQ timeline (ms, this radio's own clock). RECEIVER: owed->keyed = how long the ACK waited
     * (incl. "a call is still active"), and the ACK over's length. SENDER: the last over's un-key->armed, and
     * where the latest carrier event landed relative to armed (negative = parsed before armed completed). */
    puts_("\n  arqtime: ack owed->key last="); putdec((int)g_ctlb_due2key_last);
    puts_(" min=");  if (g_ctlb_due2key_min == 0xFFFFFFFFu) puts_("-"); else putdec((int)g_ctlb_due2key_min);
    puts_(" max=");  putdec((int)g_ctlb_due2key_max);
    puts_(" over="); putdec((int)g_ctlb_ackover_ms);
    puts_("  | last over: unkey->armed="); putdec((int)(g_ctlb_t_armed_tick - g_ctlb_t_unkey_tick));
    puts_(" carrier-after-armed=");
    if (g_cd_0c_tick && g_ctlb_t_armed_tick) putdec((int)(int32_t)(g_cd_0c_tick - g_ctlb_t_armed_tick)); else puts_("none");
    /* the last train, timed (ctl_burst_tx.inc.c): key ms, then one gap per burst in the order
     * aired — 5 preambles, header, blocks — then un-key ms. ~60 per burst = the SCT paced us at the
     * slot rate; single digits = it did not, and the receiver will show it. DECIMAL ms throughout. */
    puts_("\n  last data key: level="); putdec(g_data_key_pl1);
    puts_(" (1..5=Very Low..Turbo, 0=voice setting, 128+e = pairing rung e/8 of Very Low) DAC APC=");
    put_apc(g_data_key_apc);                                   /* what the power policy actually keyed (R-M5 both bases) */
    { unsigned k; puts_("  history (code dec/APC dec/type hex, oldest first, of "); putdec(g_data_key_n); puts_(" since boot):");
      for (k = 0; k < g_data_key_hn; k++) { putc_(' '); putdec(g_data_key_hist[k]); putc_('/'); putdec(g_data_key_hapc[k]);
                                            putc_('/'); puthex(g_data_key_htype[k], 2); }
      if (!g_data_key_hn) puts_(" none"); }
    puts_("\n  last train: key="); putdec((int)g_ctlb_t_key_ms); puts_("ms bursts(ms)=");
    for (uint8_t i = 0; i < g_ctlb_t_n; i++) { putc_(' '); putdec((int)g_ctlb_t_ms[i]); }
    if (!g_ctlb_t_n) puts_(" none");
    puts_("  unkey="); putdec((int)g_ctlb_t_unkey_ms); puts_("ms");
    puts_(" rearm="); putdec((int)g_ctlb_t_rearm_ms); puts_("ms");   /* RX armed again after the over */
    puts_(" (re-arms voice+data: tail="); putdec((int)g_rearm_tail);      /* which depth: the arm tail, or */
    puts_(" full="); putdec((int)g_rearm_full); putc_(')');           /*   the full entry (chip lost the front) */
    puts_("\n  pwr="); if (g_ctlb_pwr) { puts_("fixed "); puts_(PWR_NAME[ctlb_level_for(0)]); } else puts_("auto");
                                                               /* by name: "fixed/2" reads as a number */
    puts_("\n  usage: ctl | ctl send <paylen hex> [dst DECIMAL dmrid -> individual + ARQ]   (send KEYS THE PA)\n"
          "         ctl pwr [auto|vlow|low|mid|high|turbo]   (data-burst power; pairing: its own ladder below Very Low)\n"
          "         ctl rssi  (the last control message's RSSI reads + burst times, ms from its first burst)\n"
          "         ctl rxlog [reset] (each received over and message, and what became of it, beside this radio's own\n"
          "                   overs; reset = empty it and record again, e.g. after a pairing ended and held it)\n"
          "         ctl xch   (the one control-exchange keyer: each job, sent/deferred/stopped)\n");
}

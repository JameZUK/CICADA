/* ============================================================================
 *  AESFH control channel — one authenticated, replay-protected message type,
 *  three features layered on it (all keyed from the shared root, host-testable):
 *
 *    1. auto TX power   — closed-loop power control (aesfh_pc_*)
 *    2. config sync     — versioned blob, anti-rollback (aesfh_cfg_*)
 *    3. named presence  — rotating-pseudonym discovery + liveness handshake
 *                         (aesfh_pseudonym*, aesfh_presence_*)
 *
 *  All three ride the same wire primitive:
 *    ctrl = TYPE(1) | FLAGS(1) | idx(2 LE) | counter(4 LE) | LEN(1) | payload | TAG(8)
 *    key  = HKDF(root, "aesfh-ctrl-v1" | TYPE)     -> 32B MAC key + 32B enc key
 *    TAG  = trunc8( AES-256-CMAC(Kmac, header || payload) )     (encrypt-then-MAC)
 *  Receiver keeps a per-(idx,TYPE) high-water counter -> replay AND rollback reject.
 *
 *  Further message types ride the same primitive, each in its own section below:
 *  time sync, radio check (PING/PONG), the range test (ECHO_REQ/ECHO_RPT),
 *  selective call (CALL) and the self-populating phone book (NAME_ADVERT).
 *
 *  Nothing here touches hardware: the on-air transport (SCT short-data), the RSSI
 *  register read and the reg-0x0A power LUT are the firmware's glue. This layer is
 *  pure crypto/logic, reentrant and non-blocking, and is KAT-verified in
 *  test_control + golden_vectors.
 * ========================================================================== */
#ifndef CONTROL_H
#define CONTROL_H
#include <stdint.h>
#include <stddef.h>

/* ---- wire framing -------------------------------------------------------- */
#define AESFH_CTRL_HDR    9u                       /* TYPE+FLAGS+idx(2)+counter(4)+LEN */
#define AESFH_CTRL_TAG    8u
#define AESFH_CTRL_MAXPL  64u
#define AESFH_CTRL_MAX    (AESFH_CTRL_HDR + AESFH_CTRL_MAXPL + AESFH_CTRL_TAG)

/* message TYPEs (also select the per-type subkey) */
enum {
    AESFH_CT_PRESENCE     = 0x01,   /* beacon: pseudonym | nonce                */
    AESFH_CT_PRESENCE_ACK = 0x02,   /* reply:  pseudonym | echo_nonce | nonce   */
    AESFH_CT_CFG_ADVERT   = 0x10,   /* config version + digest advertisement    */
    AESFH_CT_CFG_GRANT    = 0x11,   /* mastership grant to a named successor: to_id|new_term (grant/reclaim handover) */
    AESFH_CT_CFG_CHUNK    = 0x12,   /* one config blob fragment                 */
    AESFH_CT_CFG_REG      = 0x13,   /* a page of the net's member registry (registry.h encoding, <= 11 members) */
    AESFH_CT_PWRCTL       = 0x20,   /* rssi report + requested power delta      */
    AESFH_CT_TIMEREQ      = 0x40,   /* time request:  pseudonym | nonce         */
    AESFH_CT_TIMERESP     = 0x41    /* time reply:    pseudonym | echo | clock  */
    /* Warning: this enum is not the whole list. 0x30/0x31/0x32 are CALL/CALL_ACK/CALL_END,
     * 0x50-0x53 PING/PONG/ECHO_REQ/ECHO_RPT, declared further down this file; read them all
     * before picking a value. Checked by check_ct_types.py (any duplicate fails the build). */
};
#define AESFH_CF_ENC 0x01u          /* FLAGS: payload is AES-256-CTR encrypted   */

/* WHO A RADIO SAYS IT IS — its 24-bit DMR ID and friendly name. ONE encoding, `id(3, big-endian) | name(len)`, carried
 * by the NAME_ADVERT (phone book section) AND as the tail of every time-sync ask and reply (time sync section), so the
 * names travel with the handshake. The pair travels together for the reason the advert gives (the air speaks in DMR
 * IDs, the control channel in roster indexes). dmr_id 0 / len 0 = not sent. */
#define AESFH_PB_NAME  16u         /* max friendly-name length */
#define AESFH_PB_IDLEN 3u          /* the 24-bit DMR ID, big-endian, ahead of the name */
typedef struct { uint32_t dmr_id; uint8_t len; char name[AESFH_PB_NAME]; } aesfh_ident;

/* Build a control message into `out` (>= AESFH_CTRL_MAX). Returns total length.
 * encrypt!=0 -> payload encrypted (unique CTR from type|idx|counter) and flagged. */
size_t aesfh_ctrl_build(uint8_t *out, const uint8_t root[32],
                        uint8_t type, uint16_t radio_index, uint32_t counter,
                        const uint8_t *payload, uint8_t plen, int encrypt);

/* Parse + verify `msg`. Returns 1 iff the tag is valid AND (high_water==NULL OR
 * counter > *high_water); on success updates *high_water and fills the out params
 * (payload decrypted if it was flagged). Returns 0 on bad tag / replay / malformed. */
int aesfh_ctrl_open(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                    uint8_t *type_out, uint16_t *idx_out, uint32_t *counter_out,
                    uint8_t *payload_out, uint8_t *plen_out, uint32_t *high_water);

/* THE COUNTER IS TIME-BASED, SO IT SURVIVES A REBOOT. A RAM counter restarting at 1 would make every peer refuse
 * every message as a REPLAY after a reboot, and a rebooted RECEIVER, having forgotten its high-waters, would accept a
 * replay. Binding the counter to the shared clock closes both:
 *   counter = max(prev + 1, clock_s * AESFH_CTR_PER_SEC)
 * so it only ever rises, jumps past any pre-reboot value, and says (to 1/2 s) when it was minted.
 * Note: `clock_s` is the RTC in WHATEVER BASE the net runs, NOT assumed Unix (a net's clock may read ~2.3e6 s). 2/s
 * fits 32 bits for any base below 2^31 s and is above the air's rate: one control message takes >= ~1 s on air, so a
 * radio cannot out-send it (test_control pins the 2-in-a-second boundary). A clock reading 0 falls back to prev+1. */
#define AESFH_CTR_PER_SEC     2u
uint32_t aesfh_ctrl_counter_next(uint32_t prev, uint32_t clock_s);
/* The receiver's half: 1 iff `counter` was minted within ±window_s of `clock_s` (or our clock reads 0,
 * when there is nothing to judge by — the high-water still applies). A receiver that rebooted has an
 * empty high-water table; this is what still refuses an old capture replayed at it. The window must be at
 * least the pseudonym epoch guard (±1 h at guard 1) so it never refuses what the rest accepts. */
#define AESFH_CTR_FRESH_S     7200u
int aesfh_ctrl_counter_fresh(uint32_t counter, uint32_t clock_s, uint32_t window_s);

/* ---- (3) rotating pseudonym / presence ----------------------------------- */
#define AESFH_ID_LEN 8u
/* Per-epoch pseudonym for a radio: trunc8(HMAC(root,"aesfh-id-v1"|idx|epoch)).
 * Changes every epoch so outsiders can't track a radio by a static id. */
void aesfh_pseudonym(uint8_t id[AESFH_ID_LEN], const uint8_t root[32],
                     uint16_t radio_index, uint32_t epoch);
/* Resolve a heard pseudonym -> radio_index by scanning [0,nmax) over epoch±guard.
 * Returns the index, or -1 if unrecognized (not one of ours). Costs up to nmax x (2 guard + 1) HMACs: the message
 * checks below do not use it (see aesfh_pseudonym_of). */
int  aesfh_pseudonym_resolve(const uint8_t id[AESFH_ID_LEN], const uint8_t root[32],
                             uint16_t nmax, uint32_t epoch, int guard);
/* Is `id` the pseudonym of index `idx` in an epoch within epoch±guard? Returns idx, or -1 (also when idx >= nmax).
 * Every *_check below calls it with the index the message's authenticated header names: the sender is that index, and
 * the pseudonym must agree with it. The cost is 2 guard + 1 HMACs per message whatever the size of the net (a scan of
 * the index space would be nmax x (2 guard + 1): 196,602 at 65,534 indices). `nmax` is one past the highest index the
 * caller accepts; a net's indices are 0..AESFH_REG_IDX_END-1 (registry.h). */
int  aesfh_pseudonym_of(const uint8_t id[AESFH_ID_LEN], const uint8_t root[32], uint16_t idx,
                        uint16_t nmax, uint32_t epoch, int guard);

/* Presence beacon  : payload = pseudonym(8) | nonce(4 LE).            */
size_t aesfh_presence_beacon(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                             uint32_t counter, uint32_t epoch, uint32_t nonce);
/* Presence ack     : payload = pseudonym(8) | echo_nonce(4) | nonce(4). */
size_t aesfh_presence_ack(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                          uint32_t counter, uint32_t epoch, uint32_t echo_nonce, uint32_t nonce);
/* Verify an ack proves liveness for the nonce we beaconed: opens `msg`, checks the
 * echoed nonce matches `sent_nonce`, resolves the peer. Returns peer index or -1. */
int  aesfh_presence_ack_check(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                              uint16_t nmax, uint32_t epoch, int guard, uint32_t sent_nonce,
                              uint32_t *peer_nonce_out);

/* ---- (4) time sync ------------------------------------------------------- */
/* Keeps the FH schedule alive: the hop channel is a step function of the RTC, and
 * agreement = 1 - skew/DWELL (DWELL 8 s), so >=8 s of skew is TOTAL loss, not degradation.
 * The safety policy that decides whether to APPLY a correction is the monitor's timesync_policy.inc.c
 * (ts_offset / ts_decide, host-tested).
 *
 * Deliberately the SAME shape as presence beacon/ack: the nonce echo already proves liveness and
 * binds a reply to OUR request, which is exactly what a round-trip time estimate needs. Reusing it
 * avoids a second handshake with its own failure modes.
 *
 * Both messages carry the operator's name ENCRYPTED whenever the sender's encryption is ready (below). Presence and
 * PING/PONG are authenticated only. */
#define AESFH_STRATUM_GPS   0u     /* GPS-disciplined                              */
#define AESFH_STRATUM_NONE  255u   /* unsynced: no authority, never accepted from  */

/* TIMERESP `flags`: who is answering, so the asker can follow the MASTER's chain. */
#define AESFH_TSF_MASTER  0x01u    /* the responder believes it is the net's (plan) master      */
#define AESFH_TSF_GPS     0x02u    /* the root of the responder's chain is on GPS                */

/* A time-sync message may carry its sender's identity as a TAIL, `id(3) | name(0..16)`, and a message with a tail is
 * ENCRYPTED (AESFH_CF_ENC, CTR: same length on air): the operator's name never goes out in the clear. `me` NULL builds
 * the tail-less format — plain, MAC-only — which a radio sends while its encryption is not ready (a lost clock cannot
 * mint a fresh CTR counter, and asking for the time is how it gets one back). A check accepts plain + no tail, or
 * encrypted + base+3..base+19, and refuses anything else. `peer_out` NULL = not wanted, else zeroed when absent.
 * Cost: TIMEREQ 4 -> 6 confirmed blocks, TIMERESP 5 -> 7, with a 16-char name.
 * TIMEREQ  payload = pseudonym(8) | nonce(4) | level(1)                 -> total 13 (+ identity tail)
 * `level` = the power level the request was keyed at (0..4, as a PING's); the responder keys its TIMERESP at THAT
 * level, as a PONG mirrors its PING — so a reply climbs with the request instead of always going at the responder's
 * first level (Very Low under Auto). */
size_t aesfh_time_req(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                      uint32_t counter, uint32_t epoch, uint32_t nonce, uint8_t level, const aesfh_ident *me);

/* TIMERESP payload = pseudonym(8) | echo_nonce(4) | epoch_s(4) | frac_ms(2)
 *                    | stratum(1) | flags(1) | hold_ms(2) | air_ms(2)    -> total 24
 * epoch_s/frac_ms are the responder's clock AT ITS SEND; the caller turns (t0,t1,those) into an
 * offset with ts_offset_hold(). frac_ms exists because the RTC is prescaled to 1 Hz.
 * hold_ms = how long the responder HELD the request (delivered -> reply stamped). The two halves of the round trip
 * are not equal (the reply waits for an idle tick and a key-up), so Cristian's rtt/2 alone leaves half the hold as a
 * bias (measured: a >250 ms residual). With the hold it is NTP's formula: offset = srv + (rtt - hold)/2 - t1.
 * air_ms = how long the responder's last TIMERESP AIRING took (key-up..unkey; 0 = none measured since boot). On
 * half-duplex DMR data the round trip is two airings (~1.2 s each, measured), not a path delay, so the asker judges
 * (rtt - hold) against its own request airing and this one (timesync_policy ts_rtt_excess). */
/* The RESPONDER's half: verify a TIMEREQ and return the nonce to echo, read from the VERIFIED payload (never from the
 * frame's last 4 bytes, which are the CMAC tag). Returns the asker's index, or -1. */
int aesfh_time_req_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                         uint32_t epoch, int guard, uint32_t *nonce_out, uint8_t *level_out,
                         uint32_t *high_water, aesfh_ident *peer_out);   /* a level >= AESFH_PING_LEVELS is refused */
size_t aesfh_time_resp(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                       uint32_t counter, uint32_t epoch, uint32_t echo_nonce,
                       uint32_t epoch_s, uint16_t frac_ms, uint8_t stratum, uint8_t flags,
                       uint16_t hold_ms, uint16_t air_ms, const aesfh_ident *me);

/* Verify a TIMERESP is a reply to OUR request: opens it, requires the echoed nonce to match
 * `sent_nonce`, and resolves the peer. Returns the peer index, or -1. Out params are written only
 * on success. Pass `high_water` to also enforce the replay counter. */
int aesfh_time_resp_check(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                          uint16_t nmax, uint32_t epoch, int guard, uint32_t sent_nonce,
                          uint32_t *epoch_s_out, uint16_t *frac_ms_out,
                          uint8_t *stratum_out, uint8_t *flags_out, uint16_t *hold_ms_out,
                          uint16_t *air_ms_out, uint32_t *high_water, aesfh_ident *peer_out);

/* ---- (5) radio check: PING -> PONG --------------------------------------- *
 * A range check that ONLY paired radios can take part in: both messages are CMAC'd under the shared root
 * seed, and the PONG must echo the PING's fresh nonce, so an unpaired radio can neither answer nor forge an
 * answer, and an old PONG cannot be replayed against a new PING. Authenticated, not encrypted (as presence):
 * an RSSI figure is not a secret. */
enum { AESFH_CT_PING = 0x50, AESFH_CT_PONG = 0x51 };

/* POWER-RAMPED: the pinger steps up one level per PING, and each PING says which level it was keyed at; the responder
 * keys its PONG at THAT level and echoes it. `level` is the radio's power level 0..4 (Very Low/Low/Middle/High/Turbo:
 * Very Low is below stock's four); a checker refuses > 4. */
#define AESFH_PING_LEVELS 5u

/* PING payload = pseudonym(8) | nonce(4) | level(1)                     -> total 13 */
size_t aesfh_ping(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                  uint32_t counter, uint32_t epoch, uint32_t nonce, uint8_t level);
/* Verify a PING; return its nonce (to echo) and level (to answer at). Returns the pinger's index, or -1. */
int aesfh_ping_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                     uint32_t epoch, int guard, uint32_t *nonce_out, uint8_t *level_out,
                     uint32_t *high_water);

/* PONG payload = pseudonym(8) | echo_nonce(4) | rssi(1, int8) | level(1) -> total 14
 * rssi = the responder's received signal strength of the PING, in dB ABOVE THE RESPONDER'S OWN RSSI CAL ANCHOR
 *        (stock's S-meter unit; not dBm), clamped to int8;
 * level    = the power level the PONG itself was keyed at (= the PING's). */
size_t aesfh_pong(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                  uint32_t counter, uint32_t epoch, uint32_t echo_nonce, int8_t rssi_rel, uint8_t level);
/* Verify a PONG answers OUR ping (`sent_nonce`). Returns the responder's index, or -1; outputs are written
 * only on success. */
int aesfh_pong_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                     uint32_t epoch, int guard, uint32_t sent_nonce, int8_t *rssi_rel_out,
                     uint8_t *level_out, uint32_t *high_water);

/* ---- (5b) range test: ECHO_REQ -> ECHO_RPT (+ the echo itself, a voice over) -------------------------
 * Radio Check's talk-and-hear-yourself. The requester talks (an ordinary call), then sends ECHO_REQ; each paired radio that
 * kept the start of that call answers with ECHO_RPT — how much of it it recorded and how strong the requester was — and then
 * TRANSMITS the recording back. ECHO_REQ can therefore make another radio key, so it is bound exactly as the PING is: CMAC
 * under the net root (only a paired radio can ask), a fresh nonce the report must echo (an old report cannot answer a new
 * request), the anti-replay high-water, and a strict payload — a flags byte with unknown or contradictory bits and a target
 * outside the fleet are refused, never guessed at. Authenticated, not encrypted (as PING / PONG: a count and an RSSI). */
enum { AESFH_CT_ECHO_REQ = 0x52, AESFH_CT_ECHO_RPT = 0x53 };
#define AESFH_ECHO_F_LAST    0x01u    /* play back the start of MY LAST OVER (you hold it in memory)      */
#define AESFH_ECHO_F_REPLAY  0x02u    /* play back the recording you STORED from my last range test       */
#define AESFH_ECHO_ALL       0xFFu    /* target: every paired radio, each in its turn                     */
/* what the answering radio will do — the requester shows each differently */
enum { AESFH_ECHO_ST_OK = 0,          /* the echo follows this report                                     */
       AESFH_ECHO_ST_NOVOICE = 1,     /* your request arrived, but I hold no recording of you             */
       AESFH_ECHO_ST_OFF = 2,         /* Range Test Replies is switched off here                          */
       AESFH_ECHO_ST_NOSTORE = 3,     /* nothing stored to replay                                         */
       AESFH_ECHO_ST_BUSY = 4,        /* my operator is keying, or you asked again too soon               */
       AESFH_ECHO_ST_N = 5 };

/* ECHO_REQ payload = pseudonym(8) | nonce(4) | flags(1) | target(1)                    -> total 14
 * flags  = exactly ONE of AESFH_ECHO_F_LAST / AESFH_ECHO_F_REPLAY;  target = a net index < nmax, or AESFH_ECHO_ALL. */
size_t aesfh_echo_req(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                      uint32_t counter, uint32_t epoch, uint32_t nonce, uint8_t flags, uint8_t target);
/* Verify an ECHO_REQ; outputs are written only on success. Returns the requester's index, or -1. */
int aesfh_echo_req_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                         uint32_t epoch, int guard, uint32_t *nonce_out, uint8_t *flags_out,
                         uint8_t *target_out, uint32_t *high_water);

/* ECHO_RPT payload = pseudonym(8) | echo_nonce(4) | status(1) | frames(1) | rssi(1, int8) -> total 15
 * status = AESFH_ECHO_ST_*;  frames = voice sub-frames recorded of the requester's over, saturating at 255 (the ring holds
 * 256);  rssi = the requester's signal at the responder, dB above the responder's own cal anchor (the PONG's unit). */
size_t aesfh_echo_rpt(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                      uint32_t counter, uint32_t epoch, uint32_t echo_nonce, uint8_t status,
                      uint8_t frames, int8_t rssi_rel);
/* Verify an ECHO_RPT answers OUR request (`sent_nonce`). Returns the responder's index, or -1; outputs only on success. */
int aesfh_echo_rpt_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                         uint32_t epoch, int guard, uint32_t sent_nonce, uint8_t *status_out,
                         uint8_t *frames_out, int8_t *rssi_rel_out, uint32_t *high_water);


/* ---- (2) config sync (versioned, anti-rollback) -------------------------- */
/* 8-byte digest binding (version || blob) under the root — only a paired radio
 * can forge one, and it detects tamper. A blob longer than AESFH_CFG_BLOB_MAX is never judged: no digest (all-ones)
 * and aesfh_cfg_accept refuses it (truncating it would leave the tail unauthenticated). */
#define AESFH_CFG_BLOB_MAX 512u
void aesfh_cfg_digest(uint8_t dig[8], const uint8_t root[32],
                      uint32_t version, const uint8_t *blob, size_t len);
/* Accept an incoming config iff new_version > cur_version AND the digest verifies.
 * Returns 1 = apply it, 0 = reject (stale/rollback/tampered). */
int  aesfh_cfg_accept(uint32_t cur_version, uint32_t new_version, const uint8_t root[32],
                      const uint8_t *blob, size_t len, const uint8_t dig[8]);

/* ---- (4) selective / individual call ("call a radio by name") ------------
 * Addressed control messages over the same primitive. Every net member receives
 * the broadcast frame and verifies the MAC, but only the ADDRESSED radio rings.
 * A voice call then keys audio either from the net root (private from OUTSIDERS)
 * or, with AESFH_CALL_PRIVATE, from a pairwise X25519 root (private even from
 * net-mates — derive that root with aesfh_pair(), see kex.h). The ring flow:
 *   caller -> CALL{to_idx, call_nonce, sess_nonce}          (target rings)
 *   callee -> CALL_ACK{echo call_nonce, ACCEPT|REJECT|BUSY} (proves liveness)
 *   both   -> voice session on sess_nonce ; either -> CALL_END{echo call_nonce} */
enum { AESFH_CT_CALL = 0x30, AESFH_CT_CALL_ACK = 0x31, AESFH_CT_CALL_END = 0x32 };
#define AESFH_CALL_VOICE   0x01u    /* voice call (else alert-only ring)           */
#define AESFH_CALL_PRIVATE 0x02u    /* audio keyed pairwise (net-mates can't hear)  */
enum { AESFH_CALL_ACCEPT = 0, AESFH_CALL_REJECT = 1, AESFH_CALL_BUSY = 2 };
#define AESFH_CALL_ANY 0xFFFFu      /* my_idx sentinel: observe every call (net awareness) */

typedef struct { uint16_t from_idx, to_idx; uint8_t flags, status;
                 uint32_t call_nonce, sess_nonce; } aesfh_call_t;

/* CALL (ring an addressed radio), CALL_ACK (accept/reject/busy), CALL_END (hangup).
 * Payloads are encrypted (outsiders can't even see who's calling whom). */
size_t aesfh_call_request(uint8_t *out, const uint8_t root[32], uint16_t from_idx, uint32_t counter,
                          uint16_t to_idx, uint32_t call_nonce, uint32_t sess_nonce, uint8_t flags);
size_t aesfh_call_answer(uint8_t *out, const uint8_t root[32], uint16_t from_idx, uint32_t counter,
                         uint32_t echo_call_nonce, uint8_t status);
size_t aesfh_call_end(uint8_t *out, const uint8_t root[32], uint16_t from_idx, uint32_t counter,
                      uint32_t echo_call_nonce);
/* Open a CALL/ACK/END. Returns 1 iff the MAC verifies (+ replay ok) AND — for a CALL —
 * it's addressed to my_idx (or my_idx==AESFH_CALL_ANY). Fills *c and *type_out. */
int aesfh_call_open(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t my_idx,
                    uint8_t *type_out, aesfh_call_t *c, uint32_t *high_water);

/* ---- (5) auto-populating phone book -------------------------------------- */
/* The roster fills itself: (a) presence auto-adds heard radios (idx+RSSI+last-heard);
 * (b) a NAME_ADVERT (self-asserted friendly name, encrypted) fills the name; (c) the
 * whole table can then ride config-sync to the net. No manual entry needed. */
#define AESFH_CT_NAME 0x03u        /* self-asserted friendly-name announcement */
/* AESFH_PB_NAME / AESFH_PB_IDLEN: defined with aesfh_ident, near the top (time sync uses them too) */
#define AESFH_PB_MAX  32u          /* roster capacity */

/* NAME_ADVERT: encrypted payload = dmr_id[3] (big-endian) || friendly name.
 * THE DMR ID RIDES WITH THE NAME, DELIBERATELY. The control channel speaks in net index, the air (a call's
 * LC) in 24-bit DMR ID. One advert carries the whole binding — "idx N is DMR ID X and is called Y" — as a
 * single authenticated statement from the only radio that knows it, so a name learned over the air can
 * label an incoming call without correlating facts from two paths. */
size_t aesfh_name_advert(uint8_t *out, const uint8_t root[32], uint16_t radio_index, uint32_t counter,
                         uint32_t dmr_id, const char *name, uint8_t len);
int    aesfh_name_open(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                       uint16_t *idx_out, uint32_t *dmr_id_out,
                       char *name_out, uint8_t *len_out, uint32_t *high_water);

/* heard_h: the UTC hour this radio last heard the peer (aesfh_pb_hour; 0 = never, or no clock). It sits in what was the
 * padding after rssi, so the entry stays 32 B. last_heard is the elapsed measure (presence); heard_h is a wall-clock one
 * that a reboot keeps (the firmware stores it), for "heard within the last day" (aesfh_pb_expected). */
typedef struct { uint16_t idx; uint8_t present, named; int16_t rssi; uint16_t heard_h; uint32_t last_heard;
                 uint32_t dmr_id;            /* 0 = not learned yet */
                 char name[AESFH_PB_NAME]; } aesfh_pb_entry;
typedef struct { aesfh_pb_entry e[AESFH_PB_MAX]; uint16_t n; } aesfh_pb_t;

/* ---- who a Radio Check waits for (#116, operator 2026-12-02: "Keep ramping for unheard", "Store last-heard time") ----
 * A check keeps stepping up power while a member it EXPECTS has not answered: one present now, or one heard within
 * AESFH_PB_RECENT_H hours by the clock — so a member the radio has not heard since its own reboot, whose lowest-power
 * PING arrived damaged, is tried again higher; and a member gone for more than a day (a retired index, a radio switched
 * off) no longer drives every check to full power. The hour: UTC hours since 2026-01-01 (AESFH_PB_HOUR_EPOCH), in 16 bits,
 * 0 = none. It wraps every 65,536 h (7.48 years): an age is the difference modulo 2^16, so a peer unheard for a whole
 * multiple of that reads as recent — one extra ramp, nothing worse. */
#define AESFH_PB_RECENT_H     24u
#define AESFH_PB_HOUR_EPOCH   1767225600u   /* 2026-01-01T00:00:00Z */
/* utc_s -> its hour (1..65535, never 0), or 0 for a time before the epoch (no clock). */
uint16_t aesfh_pb_hour(uint32_t utc_s);
/* 1 = a Radio Check expects this peer to answer: present, or heard_h within recent_h hours of now_h (now_h 0 = no clock:
 * presence only). */
int aesfh_pb_expected(const aesfh_pb_entry *e, uint16_t now_h, uint16_t recent_h);

void aesfh_pb_init(aesfh_pb_t *pb);
aesfh_pb_entry *aesfh_pb_find(aesfh_pb_t *pb, uint16_t idx);
/* Upsert on hearing a radio (from resolved presence): add if new, refresh rssi/last_heard/present.
 * Returns the entry, or NULL if the roster is full. */
aesfh_pb_entry *aesfh_pb_seen(aesfh_pb_t *pb, uint16_t idx, int16_t rssi, uint32_t now);
/* Learn/refresh a friendly name (from a NAME_ADVERT). Returns 1 on success, 0 if full. */
int  aesfh_pb_set_name(aesfh_pb_t *pb, uint16_t idx, uint32_t dmr_id,
                       const char *name, uint8_t len, uint32_t now);
/* Look a peer up by the 24-bit DMR ID seen in a call's LC. Returns NULL if unknown — the caller
 * then shows the raw ID, which is the honest fallback. dmr_id 0 never matches. */
aesfh_pb_entry *aesfh_pb_find_dmrid(aesfh_pb_t *pb, uint32_t dmr_id);
/* Mark entries not heard within ttl as not-present (entry + name are kept). */
void aesfh_pb_age(aesfh_pb_t *pb, uint32_t now, uint32_t ttl);

/* ---- (1) auto TX power (closed-loop) ------------------------------------- *
 * Inputs are one exchange's OUTCOME and the RSSI the PEER measured us at, on the radio's own scale (dB above the
 * per-unit cal anchor), so no dBm conversion is assumed. Three traps the law below avoids:
 *   - an error is not always weakness: when the peer heard us too loud it is OVERLOAD, and stepping UP makes it worse;
 *   - a no-reply must not climb by itself: a lost exchange can be an FH dwell edge (~1 send in 10), a collision, the
 *     peer in FM / on another channel / switched off, or close-range overload — climbing on each one ratchets the
 *     level up with nothing to bring it back;
 *   - the window must not be wider than the whole level range, or nothing comes back down: the peer measured
 *     LOW +57, MID +69, HIGH +72, TURBO +74 (n=5 per level), all inside a +35..+80 window.
 * THE LAW (lo = the margin floor, hi = the too-loud bound, settle = consecutive samples per down-step):
 *   OK,   rssi <  lo                 -> up 1                       (thin margin)
 *   OK,   lo <= rssi <= hi           -> this level is LAST-KNOWN-GOOD; and if the level BELOW would still clear
 *                                       lo + hyst (predicted from the measured step between the two, or `dstep`
 *                                       until that step has been measured) -> down 1 after `settle` such samples:
 *                                       Auto SEEKS the lowest level with margin instead of holding wherever it is
 *   OK,   rssi >  hi                 -> last-known-good; down 1 after `settle` consecutive such samples
 *   ERR,  rssi >  hi                 -> OVERLOAD: counts toward the same settled down-step (never on one sample)
 *   ERR,  rssi <= hi                 -> up 1
 *   NONE  (no reply — ambiguous: too weak OR too loud OR the peer not listening)
 *         the FIRST of a run         -> hold (one lost exchange is not evidence; the caller retries soon)
 *         confirmed (2nd+ in a row), steered by `heard` = how strongly WE hear the peer (same scale; or
 *         AESFH_PC_HEARD_NONE when no peer has been heard recently):
 *           heard > hi               -> down 1     (we hear them LOUD: overload, not weakness)
 *           heard < lo               -> up 1       (we hear them THIN: a weak path — climbing cannot overload)
 *           nobody heard             -> back to the ANCHOR (no evidence anyone is listening)
 *           heard in the window      -> ANCHOR <-> one above it, never further (more power is tested once; if
 *                                       that fails too the problem is not power)
 *         ANCHOR = last-known-good, or — nothing answered yet — the level the loop began at (`home`, Very Low on
 *         the radio). Do not let a never-answered loop climb one per confirmed no-reply (a "search"): against a
 *         peer that is deaf from the start that climbs to TURBO. Climbing needs positive evidence of a weak path:
 *         a thin reply, or the peer heard thin.
 * Steps are LEARNED: two consecutive OK samples on adjacent levels record the dB between them (step[]), so a
 * down-step is taken only when it is predicted to keep margin — a level whose step is larger than `dstep` is
 * tried once, measured, and never hunted. Any non-down sample resets the down run. idx is a generic index: the
 * caller maps it (5 named levels, or fine APC steps interpolated between the unit's cal points). */
enum { AESFH_PC_ERR = 0, AESFH_PC_OK = 1, AESFH_PC_NONE = 2 };   /* ERR/OK keep the mac_ok 0/1 meaning */
#define AESFH_PC_HEARD_NONE ((int16_t)-32768)  /* `heard`: no peer heard recently — no reciprocal evidence */
#define AESFH_PC_MAXLV 8                       /* idx span (max - min + 1) the step memory covers          */
#define AESFH_PC_STEP_UNKNOWN ((int16_t)-32768)
typedef struct {
    int8_t   idx, min, max;     /* power index bounds (caller maps idx -> level / APC)                  */
    int8_t   lkg;               /* last-known-good idx (an OK in or above the window); -1 = none yet     */
    int8_t   home;              /* the start idx: the bound's anchor until something is answered         */
    int16_t  lo, hi;            /* the window, peer-measured dB above its cal anchor                     */
    int16_t  dstep, hyst;       /* assumed dB per level until measured; margin kept above lo             */
    uint16_t settle, down_run;  /* consecutive down-worthy samples required before ONE step down         */
    uint16_t none_run;          /* consecutive NONE outcomes                                             */
    int8_t   prev_lvl;          /* the level of the previous OK sample (-1 = none: the run broke)        */
    int16_t  prev_rssi;         /* ...and the rssi it gave                                               */
    int16_t  step[AESFH_PC_MAXLV];   /* step[i] = dB from idx min+i to min+i+1, MEASURED (or UNKNOWN) */
} aesfh_pc_t;
void aesfh_pc_init(aesfh_pc_t *p, int8_t min, int8_t max, int8_t start,
                   int16_t lo, int16_t hi, int16_t dstep, int16_t hyst, uint16_t settle);
/* One exchange: outcome (AESFH_PC_OK/ERR/NONE) + the peer-measured rssi (ignored for NONE) + `heard`, our own
 * reception of the peer (only consulted for a confirmed NONE). Returns the new idx. */
int  aesfh_pc_update(aesfh_pc_t *p, int outcome, int16_t rssi, int16_t heard);

#endif

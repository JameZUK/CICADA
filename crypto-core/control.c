/* AESFH control channel (control.h): the authenticated message primitive (aesfh_ctrl_build / aesfh_ctrl_open), the
 * time-based counter, and every message type built on it — presence, time sync, radio check, range test, config sync,
 * selective call, name advert + phone book — plus the auto TX power law.
 *
 * Pure crypto/logic, no hardware: every function works on caller buffers, is reentrant and never blocks, so the
 * firmware may call it from any thread. The per-type subkeys and their AES schedules are wiped before every return
 * of build/open (test_wipe). A payload length is a byte off the air and is bounded before any copy
 * (test_ctrl_bounds). */
#include "control.h"
#include "kdf.h"
#include "aes256.h"
#include <string.h>

/* ---- little-endian helpers ----------------------------------------------- */
static void put16(uint8_t *p, uint16_t v){ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void put32(uint8_t *p, uint32_t v){ for(int i=0;i<4;i++) p[i]=(uint8_t)(v>>(8*i)); }
static uint16_t get16(const uint8_t *p){ return (uint16_t)(p[0] | (p[1]<<8)); }
static uint32_t get32(const uint8_t *p){ uint32_t v=0; for(int i=0;i<4;i++) v|=(uint32_t)p[i]<<(8*i); return v; }

/* Per-type subkeys: HKDF(root; info="aesfh-ctrl-v1"|type) -> 32B mac || 32B enc. */
static void ctrl_keys(const uint8_t root[32], uint8_t type, uint8_t mac[32], uint8_t enc[32]){
    uint8_t info[14]; memcpy(info, "aesfh-ctrl-v1", 13); info[13]=type;
    uint8_t okm[64];
    hkdf_sha256((const uint8_t*)"", 0, root, 32, info, sizeof info, okm, sizeof okm);
    memcpy(mac, okm, 32); memcpy(enc, okm+32, 32);
    aesfh_wipe(okm, sizeof okm);                          /* the subkeys' only copies are the caller's */
}
/* the per-type subkeys and their AES schedules are wiped before every return of build/open */
#ifdef CTRL_FAULT_NO_WIPE                                 /* fault injection (R-C3): test_wipe must FIND the subkeys */
#define CTRL_WIPE() do{ (void)mac; (void)enc; (void)mc; }while(0)
#else
#define CTRL_WIPE() do{ aesfh_wipe(mac,sizeof mac); aesfh_wipe(enc,sizeof enc); aesfh_wipe(&mc,sizeof mc); }while(0)
#endif

/* Unique 128-bit CTR block for a (type,idx,counter) payload. */
static void ctrl_ctr(uint8_t ctr[16], uint8_t type, uint16_t idx, uint32_t counter){
    memset(ctr, 0, 16);
    ctr[0]=type; put16(ctr+2, idx); put32(ctr+4, counter);
}

size_t aesfh_ctrl_build(uint8_t *out, const uint8_t root[32],
                        uint8_t type, uint16_t radio_index, uint32_t counter,
                        const uint8_t *payload, uint8_t plen, int encrypt){
    if (plen > AESFH_CTRL_MAXPL) return 0;
    uint8_t mac[32], enc[32]; ctrl_keys(root, type, mac, enc);
    uint8_t flags = encrypt ? AESFH_CF_ENC : 0u;
    out[0]=type; out[1]=flags; put16(out+2, radio_index); put32(out+4, counter); out[8]=plen;
    if (plen) {
        memcpy(out + AESFH_CTRL_HDR, payload, plen);
        if (encrypt) {                                    /* encrypt-then-MAC */
            aes256_ctx ec; aes256_init(&ec, enc);
            uint8_t ctr[16]; ctrl_ctr(ctr, type, radio_index, counter);
            aes256_ctr(&ec, ctr, out+AESFH_CTRL_HDR, out+AESFH_CTRL_HDR, plen);
            aesfh_wipe(&ec, sizeof ec);
        }
    }
    aes256_ctx mc; aes256_init(&mc, mac);
    uint8_t full[16]; aes256_cmac(&mc, out, AESFH_CTRL_HDR + plen, full);
    memcpy(out + AESFH_CTRL_HDR + plen, full, AESFH_CTRL_TAG);
    CTRL_WIPE();
    return (size_t)AESFH_CTRL_HDR + plen + AESFH_CTRL_TAG;
}

int aesfh_ctrl_open(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                    uint8_t *type_out, uint16_t *idx_out, uint32_t *counter_out,
                    uint8_t *payload_out, uint8_t *plen_out, uint32_t *high_water){
    if (mlen < AESFH_CTRL_HDR + AESFH_CTRL_TAG) return 0;
    uint8_t type = msg[0], flags = msg[1], plen = msg[8];
    /* the build side caps plen at AESFH_CTRL_MAXPL, but LEN is a byte off the air: without this check a
     * correctly-MACed message from any key holder with plen 65..255 would overrun every caller's pl[MAXPL] buffer
     * on the stack (memcpy below). payload_out is AESFH_CTRL_MAXPL bytes by contract (control.h). */
    if (plen > AESFH_CTRL_MAXPL) return 0;
    if ((size_t)AESFH_CTRL_HDR + plen + AESFH_CTRL_TAG != mlen) return 0;
    uint16_t idx = get16(msg+2); uint32_t counter = get32(msg+4);

    uint8_t mac[32], enc[32]; ctrl_keys(root, type, mac, enc);
    aes256_ctx mc; aes256_init(&mc, mac);
    uint8_t full[16]; aes256_cmac(&mc, msg, AESFH_CTRL_HDR + plen, full);
    uint8_t diff = 0;                                      /* constant-time tag compare */
    for (unsigned i=0;i<AESFH_CTRL_TAG;i++) diff |= full[i] ^ msg[AESFH_CTRL_HDR+plen+i];
    if (diff) { CTRL_WIPE(); return 0; }

    if (high_water && counter <= *high_water) { CTRL_WIPE(); return 0; }    /* replay / rollback */

    if (plen && payload_out) {
        memcpy(payload_out, msg + AESFH_CTRL_HDR, plen);
        if (flags & AESFH_CF_ENC) {
            aes256_ctx ec; aes256_init(&ec, enc);
            uint8_t ctr[16]; ctrl_ctr(ctr, type, idx, counter);
            aes256_ctr(&ec, ctr, payload_out, payload_out, plen);
            aesfh_wipe(&ec, sizeof ec);
        }
    }
    CTRL_WIPE();
    if (type_out)    *type_out=type;
    if (idx_out)     *idx_out=idx;
    if (counter_out) *counter_out=counter;
    if (plen_out)    *plen_out=plen;
    if (high_water) *high_water = counter;
    return 1;
}

/* time-based control counter — see control.h. */
static uint32_t ctr_from_time(uint32_t clock_s){
    if (clock_s > 0xFFFFFFFFu / AESFH_CTR_PER_SEC) return 0xFFFFFFFFu;   /* past 2^31 s: saturate */
    return clock_s * AESFH_CTR_PER_SEC;                                  /* 0 when the clock reads 0 */
}
uint32_t aesfh_ctrl_counter_next(uint32_t prev, uint32_t clock_s){
    uint32_t t = ctr_from_time(clock_s);
    if (prev == 0xFFFFFFFFu) return prev;                          /* exhausted: never wrap to a replayable value */
    return t > prev ? t : prev + 1u;
}
int aesfh_ctrl_counter_fresh(uint32_t counter, uint32_t clock_s, uint32_t window_s){
    uint32_t now = ctr_from_time(clock_s), w;
    if (now == 0u) return 1;                                       /* our clock reads 0: cannot judge */
    w = window_s > 0xFFFFFFFFu / AESFH_CTR_PER_SEC ? 0xFFFFFFFFu : window_s * AESFH_CTR_PER_SEC;
    if (counter < now && now - counter > w) return 0;              /* minted too long ago (or by an unset clock) */
    if (counter > now && counter - now > w) return 0;              /* from the far future: would poison the high-water */
    return 1;
}

/* ---- (3) pseudonym / presence -------------------------------------------- */
void aesfh_pseudonym(uint8_t id[AESFH_ID_LEN], const uint8_t root[32],
                     uint16_t radio_index, uint32_t epoch){
    uint8_t m[17]; memcpy(m, "aesfh-id-v1", 11); put16(m+11, radio_index); put32(m+13, epoch);
    uint8_t h[32]; hmac_sha256(root, 32, m, sizeof m, h);
    memcpy(id, h, AESFH_ID_LEN);
}
int aesfh_pseudonym_resolve(const uint8_t id[AESFH_ID_LEN], const uint8_t root[32],
                            uint16_t nmax, uint32_t epoch, int guard){
    for (int d = -guard; d <= guard; d++) {                /* tolerate ±guard epoch skew */
        uint32_t e = epoch + (uint32_t)d;
        for (uint16_t r = 0; r < nmax; r++) {
            uint8_t cand[AESFH_ID_LEN]; aesfh_pseudonym(cand, root, r, e);
            if (memcmp(cand, id, AESFH_ID_LEN) == 0) return (int)r;
        }
    }
    return -1;
}
int aesfh_pseudonym_of(const uint8_t id[AESFH_ID_LEN], const uint8_t root[32], uint16_t idx,
                       uint16_t nmax, uint32_t epoch, int guard){
#ifdef AESFH_PS_FAULT_SCAN                                 /* fault injection (R-C3): the header ignored, the index space searched */
    (void)idx; return aesfh_pseudonym_resolve(id, root, nmax, epoch, guard);
#else
    if (idx >= nmax) return -1;
    for (int d = -guard; d <= guard; d++) {                /* tolerate ±guard epoch skew */
        uint8_t cand[AESFH_ID_LEN]; aesfh_pseudonym(cand, root, idx, epoch + (uint32_t)d);
        if (memcmp(cand, id, AESFH_ID_LEN) == 0) return (int)idx;
    }
    return -1;
#endif
}

size_t aesfh_presence_beacon(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                             uint32_t counter, uint32_t epoch, uint32_t nonce){
    uint8_t pl[AESFH_ID_LEN + 4];
    aesfh_pseudonym(pl, root, radio_index, epoch); put32(pl+AESFH_ID_LEN, nonce);
    return aesfh_ctrl_build(out, root, AESFH_CT_PRESENCE, radio_index, counter, pl, sizeof pl, 0);
}
size_t aesfh_presence_ack(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                          uint32_t counter, uint32_t epoch, uint32_t echo_nonce, uint32_t nonce){
    uint8_t pl[AESFH_ID_LEN + 8];
    aesfh_pseudonym(pl, root, radio_index, epoch);
    put32(pl+AESFH_ID_LEN, echo_nonce); put32(pl+AESFH_ID_LEN+4, nonce);
    return aesfh_ctrl_build(out, root, AESFH_CT_PRESENCE_ACK, radio_index, counter, pl, sizeof pl, 0);
}
int aesfh_presence_ack_check(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                             uint16_t nmax, uint32_t epoch, int guard, uint32_t sent_nonce,
                             uint32_t *peer_nonce_out){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, NULL)) return -1;
    if (type != AESFH_CT_PRESENCE_ACK || plen != AESFH_ID_LEN + 8) return -1;
    if (get32(pl+AESFH_ID_LEN) != sent_nonce) return -1;   /* liveness: echoes our nonce */
    if (peer_nonce_out) *peer_nonce_out = get32(pl+AESFH_ID_LEN+4);
    return aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
}

/* THE identity encoding (control.h aesfh_ident): id(3, big-endian) | name(len). put: returns the bytes written (0 for
 * no identity). get: n = the tail's length; 0 -> *out zeroed, accepted; 3..3+AESFH_PB_NAME -> decoded; anything else
 * -> 0 (refuse). */
static uint8_t id_tail_put(uint8_t *p, const aesfh_ident *me){
    uint8_t i, len;
    if (!me) return 0;
    len = me->len > AESFH_PB_NAME ? AESFH_PB_NAME : me->len;
    p[0] = (uint8_t)(me->dmr_id >> 16); p[1] = (uint8_t)(me->dmr_id >> 8); p[2] = (uint8_t)me->dmr_id;
    for (i = 0; i < len; i++) p[AESFH_PB_IDLEN + i] = (uint8_t)me->name[i];
    return (uint8_t)(AESFH_PB_IDLEN + len);
}
static int id_tail_get(const uint8_t *p, uint8_t n, aesfh_ident *out){
    uint8_t i;
    if (n && (n < AESFH_PB_IDLEN || n > AESFH_PB_IDLEN + AESFH_PB_NAME)) return 0;
    if (!out) return 1;
    out->dmr_id = 0; out->len = 0;
    if (!n) return 1;
#ifndef AESFH_TS_FAULT_TAIL_IGNORED          /* fault injection (R-C3): drop the decoded tail */
    out->dmr_id = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    out->len = (uint8_t)(n - AESFH_PB_IDLEN);
    for (i = 0; i < out->len; i++) out->name[i] = (char)p[AESFH_PB_IDLEN + i];
#else
    (void)p; (void)i;
#endif
    return 1;
}
/* THE IDENTITY RIDES ENCRYPTED, AND ONLY IT DOES. A message built with an identity is encrypted (the name is the
 * operator's); one built without (`me` NULL — the sender's encryption is not ready: no clock to mint a fresh CTR
 * counter) is the plain MAC-only format, byte for byte, so a radio that has lost its clock can still ask for the time.
 * The checks hold the same rule (ts_enc_ok): a tail must be encrypted and an encrypted message must carry one — never
 * a name in the clear. */
#ifndef AESFH_TS_FAULT_PLAIN
#define TS_ENC(me) ((me) != 0)
#else
#define TS_ENC(me) 0                           /* fault injection (R-C3): the tail goes out in the clear */
#endif
static int ts_enc_ok(const uint8_t *msg, uint8_t tail){
#ifndef AESFH_TS_FAULT_ENC_ANY                 /* fault injection (R-C3): any mix accepted */
    return ((msg[1] & AESFH_CF_ENC) != 0) == (tail != 0);
#else
    (void)msg; (void)tail; return 1;
#endif
}
size_t aesfh_time_req(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                      uint32_t counter, uint32_t epoch, uint32_t nonce, uint8_t level, const aesfh_ident *me){
    uint8_t pl[AESFH_ID_LEN + 5 + AESFH_PB_IDLEN + AESFH_PB_NAME];
    aesfh_pseudonym(pl, root, radio_index, epoch); put32(pl+AESFH_ID_LEN, nonce);
    pl[AESFH_ID_LEN+4] = level;                          /* the reply mirrors it */
    const uint8_t n = (uint8_t)(AESFH_ID_LEN + 5 + id_tail_put(pl + AESFH_ID_LEN + 5, me));
    return aesfh_ctrl_build(out, root, AESFH_CT_TIMEREQ, radio_index, counter, pl, n, TS_ENC(me));
}

int aesfh_time_req_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                         uint32_t epoch, int guard, uint32_t *nonce_out, uint8_t *level_out,
                         uint32_t *high_water, aesfh_ident *peer_out){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return -1;
    if (type != AESFH_CT_TIMEREQ || plen < AESFH_ID_LEN + 5) return -1;
    if (!id_tail_get(pl + AESFH_ID_LEN + 5, (uint8_t)(plen - AESFH_ID_LEN - 5), 0)) return -1;   /* the tail's length */
    if (!ts_enc_ok(msg, (uint8_t)(plen - AESFH_ID_LEN - 5))) return -1;                       /* encrypted */
    if (pl[AESFH_ID_LEN+4] >= AESFH_PING_LEVELS) return -1;   /* never key at a level that does not exist */
    int peer = aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
    if (peer < 0) return -1;
    if (nonce_out) *nonce_out = get32(pl+AESFH_ID_LEN);    /* from the VERIFIED payload, never the frame tail */
    if (level_out) *level_out = pl[AESFH_ID_LEN+4];
    (void)id_tail_get(pl + AESFH_ID_LEN + 5, (uint8_t)(plen - AESFH_ID_LEN - 5), peer_out);
    return peer;
}

size_t aesfh_time_resp(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                       uint32_t counter, uint32_t epoch, uint32_t echo_nonce,
                       uint32_t epoch_s, uint16_t frac_ms, uint8_t stratum, uint8_t flags,
                       uint16_t hold_ms, uint16_t air_ms, const aesfh_ident *me){
    uint8_t pl[AESFH_ID_LEN + 16 + AESFH_PB_IDLEN + AESFH_PB_NAME];
    aesfh_pseudonym(pl, root, radio_index, epoch);
    put32(pl+AESFH_ID_LEN,      echo_nonce);
    put32(pl+AESFH_ID_LEN+4,    epoch_s);
    put16(pl+AESFH_ID_LEN+8,    frac_ms);
    pl[AESFH_ID_LEN+10] = stratum;
    pl[AESFH_ID_LEN+11] = flags;
    put16(pl+AESFH_ID_LEN+12,   hold_ms);            /* the responder's hold (NTP's T2-T1) */
    put16(pl+AESFH_ID_LEN+14,   air_ms);             /* its last reply airing (0 = not yet measured) */
    const uint8_t n = (uint8_t)(AESFH_ID_LEN + 16 + id_tail_put(pl + AESFH_ID_LEN + 16, me));
    return aesfh_ctrl_build(out, root, AESFH_CT_TIMERESP, radio_index, counter, pl, n, TS_ENC(me));
}

int aesfh_time_resp_check(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                          uint16_t nmax, uint32_t epoch, int guard, uint32_t sent_nonce,
                          uint32_t *epoch_s_out, uint16_t *frac_ms_out,
                          uint8_t *stratum_out, uint8_t *flags_out, uint16_t *hold_ms_out,
                          uint16_t *air_ms_out, uint32_t *high_water, aesfh_ident *peer_out){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return -1;
    if (type != AESFH_CT_TIMERESP || plen < AESFH_ID_LEN + 16) return -1;
    if (!id_tail_get(pl + AESFH_ID_LEN + 16, (uint8_t)(plen - AESFH_ID_LEN - 16), 0)) return -1;   /* tail length */
    if (!ts_enc_ok(msg, (uint8_t)(plen - AESFH_ID_LEN - 16))) return -1;
    /* the echo is what makes this OUR reply and not one addressed to another radio */
    if (get32(pl+AESFH_ID_LEN) != sent_nonce) return -1;
    int peer = aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
    if (peer < 0) return -1;                      /* only fill outputs once fully verified */
    if (epoch_s_out)  *epoch_s_out  = get32(pl+AESFH_ID_LEN+4);
    if (frac_ms_out)  *frac_ms_out  = get16(pl+AESFH_ID_LEN+8);
    if (stratum_out)  *stratum_out  = pl[AESFH_ID_LEN+10];
    if (flags_out)    *flags_out    = pl[AESFH_ID_LEN+11];   /* bit0 = master, bit1 = chain root on GPS */
    if (hold_ms_out)  *hold_ms_out  = get16(pl+AESFH_ID_LEN+12);
    if (air_ms_out)   *air_ms_out   = get16(pl+AESFH_ID_LEN+14);
    (void)id_tail_get(pl + AESFH_ID_LEN + 16, (uint8_t)(plen - AESFH_ID_LEN - 16), peer_out);
    return peer;
}

/* ---- (5) radio check: PING -> PONG --------------------------------------- */
size_t aesfh_ping(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                  uint32_t counter, uint32_t epoch, uint32_t nonce, uint8_t level){
    uint8_t pl[AESFH_ID_LEN + 5];
    aesfh_pseudonym(pl, root, radio_index, epoch); put32(pl+AESFH_ID_LEN, nonce);
    pl[AESFH_ID_LEN+4] = level;
    return aesfh_ctrl_build(out, root, AESFH_CT_PING, radio_index, counter, pl, sizeof pl, 0);
}
int aesfh_ping_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                     uint32_t epoch, int guard, uint32_t *nonce_out, uint8_t *level_out,
                     uint32_t *high_water){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return -1;
    if (type != AESFH_CT_PING || plen != AESFH_ID_LEN + 5) return -1;
    if (pl[AESFH_ID_LEN+4] >= AESFH_PING_LEVELS) return -1;   /* never key at a level that does not exist */
    int peer = aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
    if (peer < 0) return -1;
    if (nonce_out) *nonce_out = get32(pl+AESFH_ID_LEN);    /* from the VERIFIED payload, never the frame tail */
    if (level_out) *level_out = pl[AESFH_ID_LEN+4];
    return peer;
}
size_t aesfh_pong(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                  uint32_t counter, uint32_t epoch, uint32_t echo_nonce, int8_t rssi_rel, uint8_t level){
    uint8_t pl[AESFH_ID_LEN + 6];
    aesfh_pseudonym(pl, root, radio_index, epoch);
    put32(pl+AESFH_ID_LEN, echo_nonce);
    pl[AESFH_ID_LEN+4] = (uint8_t)rssi_rel;
    pl[AESFH_ID_LEN+5] = level;
    return aesfh_ctrl_build(out, root, AESFH_CT_PONG, radio_index, counter, pl, sizeof pl, 0);
}
int aesfh_pong_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                     uint32_t epoch, int guard, uint32_t sent_nonce, int8_t *rssi_rel_out,
                     uint8_t *level_out, uint32_t *high_water){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return -1;
    if (type != AESFH_CT_PONG || plen != AESFH_ID_LEN + 6) return -1;
    if (get32(pl+AESFH_ID_LEN) != sent_nonce) return -1;    /* answers OUR ping, not someone else's */
    if (pl[AESFH_ID_LEN+5] >= AESFH_PING_LEVELS) return -1;
    int peer = aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
    if (peer < 0) return -1;
    if (rssi_rel_out) *rssi_rel_out = (int8_t)pl[AESFH_ID_LEN+4];
    if (level_out)    *level_out    = pl[AESFH_ID_LEN+5];
    return peer;
}

/* ---- (5b) range test: ECHO_REQ -> ECHO_RPT ------------------------------- */
size_t aesfh_echo_req(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                      uint32_t counter, uint32_t epoch, uint32_t nonce, uint8_t flags, uint8_t target){
    uint8_t pl[AESFH_ID_LEN + 6];
    aesfh_pseudonym(pl, root, radio_index, epoch); put32(pl+AESFH_ID_LEN, nonce);
    pl[AESFH_ID_LEN+4] = flags; pl[AESFH_ID_LEN+5] = target;
    return aesfh_ctrl_build(out, root, AESFH_CT_ECHO_REQ, radio_index, counter, pl, sizeof pl, 0);
}
int aesfh_echo_req_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                         uint32_t epoch, int guard, uint32_t *nonce_out, uint8_t *flags_out,
                         uint8_t *target_out, uint32_t *high_water){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return -1;
    if (type != AESFH_CT_ECHO_REQ || plen != AESFH_ID_LEN + 6) return -1;
    const uint8_t f = pl[AESFH_ID_LEN+4], t = pl[AESFH_ID_LEN+5];
#ifndef ECHO_FAULT_FLAGS_UNCHECKED        /* fault injection (R-C3): flags unchecked */
    if (f != AESFH_ECHO_F_LAST && f != AESFH_ECHO_F_REPLAY) return -1;   /* exactly one request, no unknown bits: it makes a radio KEY */
#endif
#ifndef ECHO_FAULT_TARGET_UNCHECKED       /* fault injection (R-C3): target unchecked */
    if (t != AESFH_ECHO_ALL && t >= nmax) return -1;                     /* a target that is nobody */
#endif
    int peer = aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
    if (peer < 0) return -1;
    if (nonce_out)  *nonce_out  = get32(pl+AESFH_ID_LEN);    /* from the VERIFIED payload */
    if (flags_out)  *flags_out  = f;
    if (target_out) *target_out = t;
    return peer;
}
size_t aesfh_echo_rpt(uint8_t *out, const uint8_t root[32], uint16_t radio_index,
                      uint32_t counter, uint32_t epoch, uint32_t echo_nonce, uint8_t status,
                      uint8_t frames, int8_t rssi_rel){
    uint8_t pl[AESFH_ID_LEN + 7];
    aesfh_pseudonym(pl, root, radio_index, epoch); put32(pl+AESFH_ID_LEN, echo_nonce);
    pl[AESFH_ID_LEN+4] = status; pl[AESFH_ID_LEN+5] = frames; pl[AESFH_ID_LEN+6] = (uint8_t)rssi_rel;
    return aesfh_ctrl_build(out, root, AESFH_CT_ECHO_RPT, radio_index, counter, pl, sizeof pl, 0);
}
int aesfh_echo_rpt_check(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t nmax,
                         uint32_t epoch, int guard, uint32_t sent_nonce, uint8_t *status_out,
                         uint8_t *frames_out, int8_t *rssi_rel_out, uint32_t *high_water){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return -1;
    if (type != AESFH_CT_ECHO_RPT || plen != AESFH_ID_LEN + 7) return -1;
#ifndef ECHO_FAULT_NONCE_UNCHECKED        /* fault injection (R-C3): nonce unchecked */
    if (get32(pl+AESFH_ID_LEN) != sent_nonce) return -1;    /* answers OUR request, not an older one */
#endif
    if (pl[AESFH_ID_LEN+4] >= AESFH_ECHO_ST_N) return -1;   /* a status we cannot show is not a result */
    int peer = aesfh_pseudonym_of(pl, root, idx, nmax, epoch, guard);
    if (peer < 0) return -1;
    if (status_out)   *status_out   = pl[AESFH_ID_LEN+4];
    if (frames_out)   *frames_out   = pl[AESFH_ID_LEN+5];
    if (rssi_rel_out) *rssi_rel_out = (int8_t)pl[AESFH_ID_LEN+6];
    return peer;
}

/* ---- (2) config sync ----------------------------------------------------- */
void aesfh_cfg_digest(uint8_t dig[8], const uint8_t root[32],
                      uint32_t version, const uint8_t *blob, size_t len){
    uint8_t key[32];
    hkdf_sha256((const uint8_t*)"", 0, root, 32,
                (const uint8_t*)"aesfh-cfg-v1", 12, key, 32);
    aes256_ctx c; aes256_init(&c, key); aesfh_wipe(key, sizeof key);
    /* CMAC over (version || blob) — small copy keeps it single-shot and simple.
     * A blob longer than AESFH_CFG_BLOB_MAX must not be truncated (its tail would go unauthenticated): it gets a digest
     * of all-ones that aesfh_cfg_accept never matches. The accept refuses the length first, and a sender cannot
     * advertise a blob it could not authenticate. */
    if (len > AESFH_CFG_BLOB_MAX) { memset(dig, 0xFF, 8); aesfh_wipe(&c, sizeof c); return; }
    uint8_t buf[4 + AESFH_CFG_BLOB_MAX];
    put32(buf, version); memcpy(buf+4, blob, len);
    uint8_t full[16]; aes256_cmac(&c, buf, 4 + len, full);
    memcpy(dig, full, 8);
    aesfh_wipe(&c, sizeof c);
}
int aesfh_cfg_accept(uint32_t cur_version, uint32_t new_version, const uint8_t root[32],
                     const uint8_t *blob, size_t len, const uint8_t dig[8]){
#ifndef CFG_FAULT_LONG_BLOB               /* fault injection (R-C3): judge a truncated prefix */
    if (len > AESFH_CFG_BLOB_MAX) return 0;                /* never a truncated judgement */
#endif
    if (new_version <= cur_version) return 0;              /* anti-rollback */
    uint8_t want[8]; aesfh_cfg_digest(want, root, new_version, blob, len);
    uint8_t diff = 0; for (int i=0;i<8;i++) diff |= want[i]^dig[i];
    return diff == 0;
}

/* ---- (4) selective / individual call ------------------------------------- */
size_t aesfh_call_request(uint8_t *out, const uint8_t root[32], uint16_t from_idx, uint32_t counter,
                          uint16_t to_idx, uint32_t call_nonce, uint32_t sess_nonce, uint8_t flags){
    uint8_t pl[13];
    put16(pl,from_idx); put16(pl+2,to_idx); pl[4]=flags; put32(pl+5,call_nonce); put32(pl+9,sess_nonce);
    return aesfh_ctrl_build(out,root,AESFH_CT_CALL,from_idx,counter,pl,sizeof pl,1);   /* encrypted */
}
size_t aesfh_call_answer(uint8_t *out, const uint8_t root[32], uint16_t from_idx, uint32_t counter,
                         uint32_t echo_call_nonce, uint8_t status){
    uint8_t pl[7]; put16(pl,from_idx); pl[2]=status; put32(pl+3,echo_call_nonce);
    return aesfh_ctrl_build(out,root,AESFH_CT_CALL_ACK,from_idx,counter,pl,sizeof pl,1);
}
size_t aesfh_call_end(uint8_t *out, const uint8_t root[32], uint16_t from_idx, uint32_t counter,
                      uint32_t echo_call_nonce){
    uint8_t pl[6]; put16(pl,from_idx); put32(pl+2,echo_call_nonce);
    return aesfh_ctrl_build(out,root,AESFH_CT_CALL_END,from_idx,counter,pl,sizeof pl,1);
}
int aesfh_call_open(const uint8_t *msg, size_t mlen, const uint8_t root[32], uint16_t my_idx,
                    uint8_t *type_out, aesfh_call_t *c, uint32_t *high_water){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx;
    if (!aesfh_ctrl_open(msg,mlen,root,&type,&idx,NULL,pl,&plen,high_water)) return 0;
    if (type_out) *type_out = type;
    memset(c, 0, sizeof *c);
    if (type == AESFH_CT_CALL) {
        if (plen != 13) return 0;
        c->from_idx=get16(pl); c->to_idx=get16(pl+2); c->flags=pl[4];
        c->call_nonce=get32(pl+5); c->sess_nonce=get32(pl+9);
        return (my_idx == AESFH_CALL_ANY || c->to_idx == my_idx);   /* only ring if addressed */
    } else if (type == AESFH_CT_CALL_ACK) {
        if (plen != 7) return 0;
        c->from_idx=get16(pl); c->status=pl[2]; c->call_nonce=get32(pl+3); return 1;
    } else if (type == AESFH_CT_CALL_END) {
        if (plen != 6) return 0;
        c->from_idx=get16(pl); c->call_nonce=get32(pl+2); return 1;
    }
    return 0;
}

/* ---- (5) name advert + auto-populating phone book ------------------------ */
size_t aesfh_name_advert(uint8_t *out, const uint8_t root[32], uint16_t radio_index, uint32_t counter,
                         uint32_t dmr_id, const char *name, uint8_t len){
    uint8_t pl[AESFH_PB_IDLEN + AESFH_PB_NAME];
    aesfh_ident me; uint8_t i;
    if (len > AESFH_PB_NAME) len = AESFH_PB_NAME;
    me.dmr_id = dmr_id; me.len = len; for (i = 0; i < len; i++) me.name[i] = name[i];
    return aesfh_ctrl_build(out, root, AESFH_CT_NAME, radio_index, counter,
                            pl, id_tail_put(pl, &me), 1);   /* encrypted; the one identity encoding */
}
int aesfh_name_open(const uint8_t *msg, size_t mlen, const uint8_t root[32],
                    uint16_t *idx_out, uint32_t *dmr_id_out,
                    char *name_out, uint8_t *len_out, uint32_t *high_water){
    uint8_t type, pl[AESFH_CTRL_MAXPL], plen; uint16_t idx; uint8_t i; aesfh_ident who;
    if (!aesfh_ctrl_open(msg, mlen, root, &type, &idx, NULL, pl, &plen, high_water)) return 0;
    if (type != AESFH_CT_NAME) return 0;
    /* malformed: the id is mandatory (plen 0 is a tail-less message, not an advert); one decoder (id_tail_get), so an
     * over-long name is REFUSED, not clamped */
    if (plen < AESFH_PB_IDLEN || !id_tail_get(pl, plen, &who)) return 0;
    if (idx_out)    *idx_out = idx;
    if (dmr_id_out) *dmr_id_out = who.dmr_id;
    if (name_out)   for (i = 0; i < who.len; i++) name_out[i] = who.name[i];
    if (len_out)    *len_out = who.len;
    return 1;
}

void aesfh_pb_init(aesfh_pb_t *pb){ pb->n = 0; }
aesfh_pb_entry *aesfh_pb_find(aesfh_pb_t *pb, uint16_t idx){
    for (uint16_t i=0;i<pb->n;i++) if (pb->e[i].idx==idx) return &pb->e[i];
    return 0;
}
static aesfh_pb_entry *pb_upsert(aesfh_pb_t *pb, uint16_t idx){
    aesfh_pb_entry *e = aesfh_pb_find(pb, idx);
    if (e) return e;
    if (pb->n >= AESFH_PB_MAX) return 0;
    e = &pb->e[pb->n++]; memset(e, 0, sizeof *e); e->idx = idx; return e;
}
aesfh_pb_entry *aesfh_pb_seen(aesfh_pb_t *pb, uint16_t idx, int16_t rssi, uint32_t now){
    aesfh_pb_entry *e = pb_upsert(pb, idx); if (!e) return 0;
    e->present = 1; e->rssi = rssi; e->last_heard = now; return e;
}
aesfh_pb_entry *aesfh_pb_find_dmrid(aesfh_pb_t *pb, uint32_t dmr_id){
    uint16_t i;
    if (!dmr_id) return 0;                            /* 0 = not learned; never a match */
    for (i = 0; i < pb->n; i++) if (pb->e[i].dmr_id == dmr_id) return &pb->e[i];
    return 0;
}
int aesfh_pb_set_name(aesfh_pb_t *pb, uint16_t idx, uint32_t dmr_id,
                      const char *name, uint8_t len, uint32_t now){
    aesfh_pb_entry *e = pb_upsert(pb, idx); if (!e) return 0;
    if (dmr_id) e->dmr_id = dmr_id;                   /* 0 = "unknown", never overwrites a real id */
    if (len > AESFH_PB_NAME) len = AESFH_PB_NAME;
    memset(e->name, 0, AESFH_PB_NAME); memcpy(e->name, name, len);
    e->named = 1; e->last_heard = now; return 1;
}
void aesfh_pb_age(aesfh_pb_t *pb, uint32_t now, uint32_t ttl){
    for (uint16_t i=0;i<pb->n;i++) if (now - pb->e[i].last_heard > ttl) pb->e[i].present = 0;
}
_Static_assert(sizeof(aesfh_pb_entry) == 32u, "heard_h lives in the padding: a roster entry stays 32 B");
uint16_t aesfh_pb_hour(uint32_t utc_s){
    uint16_t h;
    if (utc_s < AESFH_PB_HOUR_EPOCH) return 0u;
    h = (uint16_t)((utc_s - AESFH_PB_HOUR_EPOCH) / 3600u);
    return h ? h : 1u;                                  /* 0 means "none": the epoch's own hour, and each wrap, read as 1 */
}
int aesfh_pb_expected(const aesfh_pb_entry *e, uint16_t now_h, uint16_t recent_h){
    if (e->present) return 1;
#ifdef AESFH_PB_FAULT_PRESENT_ONLY                    /* R-C3: the stored hour is never consulted -> test_control FAILS */
    return 0;
#endif
    if (!now_h || !e->heard_h) return 0;
#ifndef AESFH_PB_FAULT_NO_BOUND                       /* R-C3: heard once = expected for ever -> test_control FAILS */
    return (uint16_t)(now_h - e->heard_h) <= recent_h;
#else
    (void)recent_h; return 1;
#endif
}

/* ---- (1) auto TX power --------------------------------------------------- */
static int8_t clamp8(int v, int8_t lo, int8_t hi){ return (int8_t)(v<lo?lo:(v>hi?hi:v)); }

void aesfh_pc_init(aesfh_pc_t *p, int8_t min, int8_t max, int8_t start,
                   int16_t lo, int16_t hi, int16_t dstep, int16_t hyst, uint16_t settle){
    if (max - min + 1 > AESFH_PC_MAXLV) max = (int8_t)(min + AESFH_PC_MAXLV - 1);
    p->min=min; p->max=max; p->idx=clamp8(start,min,max); p->lkg=-1;
    p->home=p->idx;
    p->lo=lo; p->hi=hi; p->dstep=dstep; p->hyst=hyst; p->settle=settle ? settle : 1; p->down_run=0;
    p->none_run=0; p->prev_lvl=-1; p->prev_rssi=0;
    for (int i=0;i<AESFH_PC_MAXLV;i++) p->step[i]=AESFH_PC_STEP_UNKNOWN;
}
/* the dB between idx and idx-1: measured, else the assumption */
static inline int16_t pc_step_below(const aesfh_pc_t *p, int idx){
    int16_t s = p->step[idx - 1 - p->min];
    return s == AESFH_PC_STEP_UNKNOWN ? p->dstep : s;
}
int aesfh_pc_update(aesfh_pc_t *p, int outcome, int16_t rssi, int16_t heard){
    int down = 0, step = 0;                                /* step: the non-down move this sample makes */
    if (outcome == AESFH_PC_NONE) {                        /* ambiguous: too weak OR too loud OR peer away */
        p->down_run = 0; p->prev_lvl = -1;                 /* a lost exchange breaks the step measurement */
#ifndef AESFH_PC_FAULT_NONE_UNCONFIRMED                    /* fault injection (R-C3): one loss moves the level */
        if (++p->none_run < 2) return p->idx;              /* one lost exchange is not evidence: hold, retry */
#else
        ++p->none_run;
#endif
        /* the level the bound is drawn around: the last-known-good, or (nothing answered yet) the level the loop began at */
        const int8_t anchor = p->lkg >= 0 ? p->lkg : p->home;
        if (heard != AESFH_PC_HEARD_NONE && heard > p->hi)       step = -1;   /* we hear THEM loud: overload */
        else if (heard != AESFH_PC_HEARD_NONE && heard < p->lo)  step = 1;    /* we hear them thin: weak path */
        else if (heard == AESFH_PC_HEARD_NONE)                   step = anchor - p->idx;   /* nobody there: no evidence */
#ifndef AESFH_PC_FAULT_NONE_UNBOUNDED                      /* fault injection (R-C3): NONE climbs past the anchor */
        else step = (p->idx == anchor) ? 1 : anchor - p->idx;   /* AT the anchor: test one more; elsewhere: back */
#else
        else step = 1;
#endif
        p->idx = clamp8(p->idx + step, p->min, p->max);
        return p->idx;
    }
    p->none_run = 0;
    if (outcome == AESFH_PC_OK && p->prev_lvl >= 0) {      /* two OKs on adjacent levels: learn the step */
        int lo_i = p->prev_lvl < p->idx ? p->prev_lvl : p->idx, d = p->prev_lvl - p->idx;
        if (d == 1 || d == -1) {
            int16_t up_r = p->prev_lvl > p->idx ? p->prev_rssi : rssi, dn_r = p->prev_lvl > p->idx ? rssi : p->prev_rssi;
            int16_t m = (int16_t)(up_r - dn_r);
            p->step[lo_i - p->min] = m < 0 ? 0 : m;        /* a level never weakens the link: noise reads as 0 */
        }
    }
    int8_t at = p->idx;                                    /* the level this sample was measured at */
    if (rssi > p->hi) {                                    /* too loud — clean (margin) or ERR (overload) */
        down = 1;
        if (outcome == AESFH_PC_OK) p->lkg = p->idx;       /* it worked here: good, just wasteful */
    } else if (outcome == AESFH_PC_ERR || rssi < p->lo) {  /* error at sane level, or thin margin */
        step = 1;
    } else {                                               /* OK in the window */
        p->lkg = p->idx;
#ifndef AESFH_PC_FAULT_NO_SEEK_DOWN                        /* fault injection (R-C3): hold anywhere in the window */
        /* seek the lowest level with margin */
        if (p->idx > p->min && rssi - pc_step_below(p, p->idx) >= p->lo + p->hyst) down = 1;
#endif
    }
    if (down) {
        if (++p->down_run >= p->settle) { p->idx = clamp8(p->idx - 1, p->min, p->max); p->down_run = 0; }
    } else {
        p->down_run = 0; p->idx = clamp8(p->idx + step, p->min, p->max);
    }
    if (outcome == AESFH_PC_OK) { p->prev_lvl = at; p->prev_rssi = rssi; } else p->prev_lvl = -1;
    return p->idx;
}

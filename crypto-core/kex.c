/* Key establishment (kex.h): X25519 pairing, the group-root wrap, and the per-epoch forward ratchet.
 * Every function wipes its shared secrets, KEKs and expanded AES schedules before returning (test_wipe checks). */
#include "kex.h"
#include "curve25519.h"
#include "kdf.h"
#include "aes256.h"
#include <string.h>

void aesfh_pubkey(uint8_t pub[32], const uint8_t priv[32]){ x25519_base(pub, priv); }

/* pairwise: root = HKDF(salt = sorted(pubA||pubB), ikm = ECDH, info) */
int aesfh_pair(uint8_t root[32], const uint8_t my_priv[32], const uint8_t peer_pub[32]){
    uint8_t my_pub[32], shared[32], salt[64], acc = 0;
    int i;
    x25519_base(my_pub, my_priv);
    x25519(shared, my_priv, peer_pub);
    /* RFC 7748 §6.1: an all-zero result means the peer sent a low-order point and the "secret" is a public
     * constant. Refuse it (constant-time OR, no early exit). */
    for (i = 0; i < 32; i++) acc |= shared[i];
    if (!acc) { for (i = 0; i < 32; i++) root[i] = 0; return -1; }
    /* order-independent salt: smaller pubkey first */
    const uint8_t *lo = my_pub, *hi = peer_pub;
    if (memcmp(my_pub, peer_pub, 32) > 0){ lo = peer_pub; hi = my_pub; }
    memcpy(salt, lo, 32); memcpy(salt+32, hi, 32);
    hkdf_sha256(salt, 64, shared, 32,
                (const uint8_t*)"AESFH/pair-x25519/v1", 20, root, 32);
    aesfh_wipe(shared,sizeof shared);
    return 0;
}

/* The wrap/unwrap must wipe the EXPANDED AES schedules (ek, mk) as well as the KEK bytes: rk[0..31] is the key itself
 * and the rest is derivable from it. Fault injection (R-C3): -DKEX_FAULT_NO_WIPE leaves them, and test_wipe must find
 * the schedule. */
#ifdef KEX_FAULT_NO_WIPE
#define KEX_WIPE(p, n) ((void)(p), (void)(n))
#else
#define KEX_WIPE(p, n) aesfh_wipe((p), (n))
#endif
/* SIV, not a fixed counter. A KEK can wrap more than one secret (the group KEK is a function of the (controller,
 * member) key pair only), so a fixed CTR block would reuse the keystream when a second root is wrapped under it:
 * ct1 ^ ct2 = root1 ^ root2, and one known root opens every other. The 16-byte tag is the CMAC of plaintext || AD and
 * doubles as the CTR block (deterministic AEAD, the RFC 5297 shape): distinct inputs -> distinct counters; the receiver
 * decrypts with the tag, recomputes it over what it got and the AD it expects, and refuses a mismatch.
 * The MAC input is pt || ad with no length field: a protocol fixes its plaintext length (both sides pass it), so the
 * split is unambiguous, and an empty AD gives the group wrap's original bytes exactly. Both halves go through one
 * buffer `m` because aes256_cmac takes a single message. */
static void siv_ctr(const uint8_t kek[AESFH_KEK_LEN], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t n){
    aes256_ctx ek;
    aes256_init(&ek, kek);                                   /* bytes 0..31: the CTR key */
    aes256_ctr(&ek, iv, in, out, n);
    KEX_WIPE(&ek, sizeof ek);                                /* the expanded schedule IS the KEK */
}
/* m[0..ptlen) holds the plaintext; the AD is appended and the tag computed over both. */
static void siv_mac(uint8_t tag[16], const uint8_t kek[AESFH_KEK_LEN], uint8_t *m, size_t ptlen,
                    const uint8_t *ad, size_t adlen){
    aes256_ctx mk;
#ifdef KEX_FAULT_AD_UNBOUND             /* fault injection (R-C3): the AD is not authenticated -> test_siv FAILS */
    (void)ad; adlen = 0;
#endif
    if (adlen) memcpy(m + ptlen, ad, adlen);
    aes256_init(&mk, kek + 32);                              /* bytes 32..63: the CMAC key */
    aes256_cmac(&mk, m, ptlen + adlen, tag);
    KEX_WIPE(&mk, sizeof mk);
}
int aesfh_siv_wrap(uint8_t *out, const uint8_t kek[AESFH_KEK_LEN], const uint8_t *ad, size_t adlen,
                   const uint8_t *pt, size_t ptlen){
    uint8_t m[AESFH_SIV_MAX];
    if (ptlen + adlen > AESFH_SIV_MAX || ptlen + adlen < ptlen) return -1;
    memcpy(m, pt, ptlen);                                    /* a copy, so out may alias pt */
    siv_mac(out + ptlen, kek, m, ptlen, ad, adlen);          /* the tag = the SIV */
    siv_ctr(kek, out + ptlen, m, out, ptlen);                /* the ciphertext under it */
    KEX_WIPE(m, sizeof m);                                   /* the plaintext */
    return 0;
}
int aesfh_siv_unwrap(uint8_t *pt, const uint8_t kek[AESFH_KEK_LEN], const uint8_t *ad, size_t adlen,
                     const uint8_t *in, size_t ptlen){
    uint8_t m[AESFH_SIV_MAX], tag[16], diff = 0;
    unsigned i;
    if (ptlen + adlen > AESFH_SIV_MAX || ptlen + adlen < ptlen) return 0;
    siv_ctr(kek, in + ptlen, in, m, ptlen);                  /* decrypt under the SIV ... */
    siv_mac(tag, kek, m, ptlen, ad, adlen);                  /* ... then it must re-derive the SIV */
    for (i = 0; i < 16u; i++) diff |= tag[i] ^ in[ptlen + i];   /* constant-time */
    if (!diff) memcpy(pt, m, ptlen);                         /* written only when authentic */
    KEX_WIPE(m, sizeof m); aesfh_wipe(tag, sizeof tag);
    return diff ? 0 : 1;
}

/* group wrap KEK = HKDF(ECDH(ctrl,member)) -> enc(32) || mac(32) */
static void group_kek(uint8_t kek[AESFH_KEK_LEN], const uint8_t priv[32], const uint8_t peer_pub[32]){
    uint8_t shared[32];
    x25519(shared, priv, peer_pub);
    hkdf_sha256(NULL,0, shared,32, (const uint8_t*)"AESFH/group-wrap/v1",19, kek,AESFH_KEK_LEN);
    aesfh_wipe(shared,sizeof shared);
}
void aesfh_group_wrap(uint8_t wrapped[AESFH_WRAP_LEN], const uint8_t group_root[32],
                      const uint8_t ctrl_priv[32], const uint8_t member_pub[32]){
    uint8_t kek[AESFH_KEK_LEN];
    group_kek(kek, ctrl_priv, member_pub);
    (void)aesfh_siv_wrap(wrapped, kek, NULL, 0, group_root, 32);   /* 32 bytes, no AD: within AESFH_SIV_MAX */
    aesfh_wipe(kek, sizeof kek);
}
int aesfh_group_unwrap(uint8_t group_root[32], const uint8_t wrapped[AESFH_WRAP_LEN],
                       const uint8_t member_priv[32], const uint8_t ctrl_pub[32]){
    uint8_t kek[AESFH_KEK_LEN]; int ok;
    group_kek(kek, member_priv, ctrl_pub);
    ok = aesfh_siv_unwrap(group_root, kek, NULL, 0, wrapped, 32);
    aesfh_wipe(kek, sizeof kek);
    return ok;
}

/* The join handover: KEK = HKDF(ikm = K_pake, info = "AESFH/join/v1" | session), and the AD names what the wrap is
 * for — the label, the initiator's side ('A', the same side letter as its key-confirmation proof), the session, the
 * CONFIRM's flags byte and the joiner's DMR ID. The session is little-endian, as in the pairing frame and its
 * key-confirmation tag; the DMR ID is 24 bits big-endian, as in aesfh_ident. */
/* v2 (#129, the hybrid pairing): the KEK's ikm is K_pake | ss_kem — the SPAKE2 key AND the ML-KEM-1024 secret of the
 * same exchange — and the label (in the KEK's info and the AD alike) is "AESFH/join/v2", so a v1 wrap never opens as v2.
 * v1 stays until the firmware's pairing moves to v4 in one change; both go through this one context and one SIV wrap. */
#define JOIN_LBL     "AESFH/join/v1"
#define JOIN_LBL2    "AESFH/join/v2"
#define JOIN_LBL_LEN (sizeof(JOIN_LBL) - 1u)
#define JOIN_AD_LEN  (JOIN_LBL_LEN + 1u + 4u + 1u + 3u)
_Static_assert(sizeof(JOIN_LBL2) == sizeof(JOIN_LBL), "the two join labels are one length (the AD layout is shared)");
static void join_ctx(uint8_t kek[AESFH_KEK_LEN], uint8_t ad[JOIN_AD_LEN], const char *lbl, const uint8_t k_pake[32],
                     const uint8_t *ss_kem, uint32_t session, uint8_t flags, uint32_t joiner_id){
    unsigned i, k; uint8_t ikm[64]; size_t ikmlen = 32u;
    memcpy(ikm, k_pake, 32);
    if (ss_kem) {
#ifndef KEX_FAULT_JOIN2_NO_SS           /* fault injection (R-C3): the ML-KEM secret is left out -> test_siv FAILS */
        memcpy(ikm + 32, ss_kem, 32); ikmlen = 64u;
#endif
    }
    memcpy(ad, lbl, JOIN_LBL_LEN); k = JOIN_LBL_LEN;
    for (i = 0; i < 4u; i++) ad[k + i] = (uint8_t)(session >> (8u * i));    /* the KEK's info = label | session */
    hkdf_sha256(NULL, 0, ikm, ikmlen, ad, JOIN_LBL_LEN + 4u, kek, AESFH_KEK_LEN);
    KEX_WIPE(ikm, sizeof ikm);
    ad[k++] = 'A';
    for (i = 0; i < 4u; i++) ad[k++] = (uint8_t)(session >> (8u * i));
    ad[k++] = flags;
    ad[k++] = (uint8_t)(joiner_id >> 16); ad[k++] = (uint8_t)(joiner_id >> 8); ad[k] = (uint8_t)joiner_id;
}
static int join_wrap_any(uint8_t out[AESFH_JOIN_LEN], const char *lbl, const uint8_t k_pake[32], const uint8_t *ss_kem,
                         uint32_t session, uint8_t flags, uint32_t joiner_id, const uint8_t root[32], uint16_t idx){
    uint8_t kek[AESFH_KEK_LEN], ad[JOIN_AD_LEN], pt[AESFH_JOIN_PT];
    if (joiner_id == 0u || joiner_id > 0xFFFFFFu) return -1;
    join_ctx(kek, ad, lbl, k_pake, ss_kem, session, flags, joiner_id);
    memcpy(pt, root, 32); pt[32] = (uint8_t)idx; pt[33] = (uint8_t)(idx >> 8);
    (void)aesfh_siv_wrap(out, kek, ad, sizeof ad, pt, sizeof pt);   /* 34 + 22 bytes: within AESFH_SIV_MAX */
    aesfh_wipe(kek, sizeof kek); aesfh_wipe(pt, sizeof pt);
    return 0;
}
static int join_unwrap_any(uint8_t root[32], uint16_t *idx, const uint8_t in[AESFH_JOIN_LEN], const char *lbl,
                           const uint8_t k_pake[32], const uint8_t *ss_kem, uint32_t session, uint8_t flags,
                           uint32_t joiner_id){
    uint8_t kek[AESFH_KEK_LEN], ad[JOIN_AD_LEN], pt[AESFH_JOIN_PT]; int ok;
    if (joiner_id == 0u || joiner_id > 0xFFFFFFu) return 0;
    join_ctx(kek, ad, lbl, k_pake, ss_kem, session, flags, joiner_id);
    ok = aesfh_siv_unwrap(pt, kek, ad, sizeof ad, in, sizeof pt);
    if (ok) { memcpy(root, pt, 32); *idx = (uint16_t)(pt[32] | (pt[33] << 8)); }
    aesfh_wipe(kek, sizeof kek); KEX_WIPE(pt, sizeof pt);
    return ok;
}
int aesfh_join_wrap(uint8_t out[AESFH_JOIN_LEN], const uint8_t k_pake[32], uint32_t session, uint8_t flags,
                    uint32_t joiner_id, const uint8_t root[32], uint16_t idx){
    return join_wrap_any(out, JOIN_LBL, k_pake, NULL, session, flags, joiner_id, root, idx);
}
int aesfh_join_unwrap(uint8_t root[32], uint16_t *idx, const uint8_t in[AESFH_JOIN_LEN], const uint8_t k_pake[32],
                      uint32_t session, uint8_t flags, uint32_t joiner_id){
    return join_unwrap_any(root, idx, in, JOIN_LBL, k_pake, NULL, session, flags, joiner_id);
}
int aesfh_join_wrap2(uint8_t out[AESFH_JOIN_LEN], const uint8_t k_pake[32], const uint8_t ss_kem[32], uint32_t session,
                     uint8_t flags, uint32_t joiner_id, const uint8_t root[32], uint16_t idx){
    return join_wrap_any(out, JOIN_LBL2, k_pake, ss_kem, session, flags, joiner_id, root, idx);
}
int aesfh_join_unwrap2(uint8_t root[32], uint16_t *idx, const uint8_t in[AESFH_JOIN_LEN], const uint8_t k_pake[32],
                       const uint8_t ss_kem[32], uint32_t session, uint8_t flags, uint32_t joiner_id){
    return join_unwrap_any(root, idx, in, JOIN_LBL2, k_pake, ss_kem, session, flags, joiner_id);
}

uint32_t aesfh_epoch(uint64_t unixtime){ return (uint32_t)(unixtime / AESFH_EPOCH_SECONDS); }

void aesfh_ratchet_advance(aesfh_ratchet_t *r, uint32_t target_epoch){
    uint8_t next[32];
    while (r->epoch < target_epoch){
        /* next root = HKDF(prev root); prev is overwritten -> one-way / forward-secret */
        hkdf_sha256(NULL,0, r->root,32, (const uint8_t*)"AESFH/ratchet/v1",16, next,32);
        memcpy(r->root, next, 32);
        r->epoch++;
    }
    aesfh_wipe(next,sizeof next);
}

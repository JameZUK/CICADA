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
/* group wrap KEK = HKDF(ECDH(ctrl,member)) -> enc(32) || mac(32) */
static void group_kek(uint8_t enc[32], uint8_t mac[32],
                      const uint8_t priv[32], const uint8_t peer_pub[32]){
    uint8_t shared[32], okm[64];
    x25519(shared, priv, peer_pub);
    hkdf_sha256(NULL,0, shared,32, (const uint8_t*)"AESFH/group-wrap/v1",19, okm,64);
    memcpy(enc,okm,32); memcpy(mac,okm+32,32);
    aesfh_wipe(shared,sizeof shared); aesfh_wipe(okm,sizeof okm);
}
/* SIV, not a fixed counter. The KEK is a function of the (controller, member) key pair only, so a fixed CTR block
 * would reuse the keystream when a second group root is wrapped to the same member: ct1 ^ ct2 = root1 ^ root2, and
 * one known root opens every other. The 16-byte tag is the CMAC of the PLAINTEXT and doubles as the CTR block
 * (deterministic AEAD, RFC 5297 shape): distinct roots -> distinct counters; the receiver decrypts with the tag,
 * recomputes it over what it got, and refuses a mismatch. */
void aesfh_group_wrap(uint8_t wrapped[AESFH_WRAP_LEN], const uint8_t group_root[32],
                      const uint8_t ctrl_priv[32], const uint8_t member_pub[32]){
    uint8_t enc[32], mac[32], ctr[16]; aes256_ctx ek, mk;
    group_kek(enc, mac, ctrl_priv, member_pub);
    aes256_init(&mk, mac);
    aes256_cmac(&mk, group_root, 32, wrapped+32);           /* 16-byte tag = SIV over the plaintext */
    memcpy(ctr, wrapped+32, 16);
    aes256_init(&ek, enc);
    aes256_ctr(&ek, ctr, group_root, wrapped, 32);          /* ciphertext under the SIV */
    aesfh_wipe(enc,sizeof enc); aesfh_wipe(mac,sizeof mac);
    KEX_WIPE(&ek, sizeof ek); KEX_WIPE(&mk, sizeof mk);     /* the expanded schedules ARE the KEK */
}
int aesfh_group_unwrap(uint8_t group_root[32], const uint8_t wrapped[AESFH_WRAP_LEN],
                       const uint8_t member_priv[32], const uint8_t ctrl_pub[32]){
    uint8_t enc[32], mac[32], ctr[16], tag[16], pt[32]; aes256_ctx ek, mk;
    group_kek(enc, mac, member_priv, ctrl_pub);
    memcpy(ctr, wrapped+32, 16);
    aes256_init(&ek, enc);
    aes256_ctr(&ek, ctr, wrapped, pt, 32);                  /* decrypt under the SIV ... */
    aes256_init(&mk, mac);
    aes256_cmac(&mk, pt, 32, tag);                          /* ... then it must re-derive the SIV */
    uint8_t diff=0; for(int i=0;i<16;i++) diff |= tag[i]^wrapped[32+i];   /* constant-time */
    if (!diff) memcpy(group_root, pt, 32);
    aesfh_wipe(pt,sizeof pt); aesfh_wipe(enc,sizeof enc); aesfh_wipe(mac,sizeof mac);
    KEX_WIPE(&ek, sizeof ek); KEX_WIPE(&mk, sizeof mk); aesfh_wipe(tag,sizeof tag);
    return diff ? 0 : 1;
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

/* nvseal.h — seal / open one small settings object: encrypt on write, decrypt on read. The root seed's record is stored
 * on the NAND only in this form; the key that opens it never is.
 *
 * Format (NVSEAL_OVER = 32 bytes more than the payload):  nonce[16] | AES-256-CTR(payload) | CMAC tag[16]
 *   keys     enc | mac = HKDF-SHA256(salt = the MCU's 96-bit UID, ikm = the 32-byte seal key, info "aesfh-nvseal-v1"), 64 B.
 *            The seal key lives in internal flash (flash.inc.c's arm record), never on the NAND, so the NAND alone opens nothing;
 *            the UID binds a copied NAND image or a copied key record to this one MCU.
 *   counter  the nonce is the whole initial CTR block (16 random bytes per seal: two seals never share a keystream).
 *   tag      CMAC(mac, id | ver | len_lo | len_hi | nonce | ciphertext): encrypt-then-MAC, so a sealed blob moved to another
 *            object id, version or length does not open, and nothing is decrypted until the tag has matched (constant time).
 * Pure: crypto-core's aes256 / kdf only, no I/O, no libc. The firmware (flash.inc.c nvs_*_sealed) and nvstorehost.c (T11:
 * round trip, every byte flipped, wrong id / version / length / key / UID) include it. */
#ifndef NVSEAL_H
#define NVSEAL_H
#include <stdint.h>
#include "aes256.h"
#include "kdf.h"

#define NVSEAL_MAX   64u                        /* largest payload sealed (the radio record is 56 B) */
#define NVSEAL_OVER  32u                        /* nonce + tag                                       */

static inline void nvseal_keys(const uint8_t kek[32], const uint8_t uid[12], uint8_t k[64]){
    static const char info[] = "aesfh-nvseal-v1";
    hkdf_sha256(uid, 12u, kek, 32u, (const uint8_t *)info, sizeof info - 1u, k, 64u);
}
/* the tag over id | ver | len | nonce | ciphertext. m is the caller's 4 + 16 + NVSEAL_MAX scratch. */
__attribute__((noinline)) static void nvseal_tag(aes256_ctx *c, const uint8_t k[64], uint32_t id, uint32_t ver, const uint8_t *blob, uint32_t n,
                              uint8_t *m, uint8_t tag[16]){
    m[0] = (uint8_t)id; m[1] = (uint8_t)ver; m[2] = (uint8_t)n; m[3] = (uint8_t)(n >> 8);
    for(uint32_t i = 0; i < 16u + n; i++) m[4u + i] = blob[i];
    aes256_init(c, k + 32);
#ifndef NVSEAL_FAULT_TAG_SKIPS_HEADER      /* fault injection (R-C3): the tag stops binding id/ver/len; T11 must fail */
    aes256_cmac(c, m, 4u + 16u + n, tag);
#else
    aes256_cmac(c, m + 4, 16u + n, tag);
#endif
}
/* Seal src[0..n) into out[0..n+32): 1, or 0 when n is too large. */
static inline int nvseal_wrap(const uint8_t k[64], uint32_t id, uint32_t ver, const uint8_t nonce[16],
                              const uint8_t *src, uint32_t n, uint8_t *out){
    if(n > NVSEAL_MAX) return 0;
    aes256_ctx c; uint8_t m[4u + 16u + NVSEAL_MAX];
    for(uint32_t i = 0; i < 16u; i++) out[i] = nonce[i];
    aes256_init(&c, k);
    aes256_ctr(&c, out, src, out + 16, n);
    nvseal_tag(&c, k, id, ver, out, n, m, out + 16u + n);
    aesfh_wipe(&c, sizeof c); aesfh_wipe(m, sizeof m);
    return 1;
}
/* Open in[0..n+32) into dst[0..n): 1 only when the tag matches; on 0 nothing is written to dst. */
static inline int nvseal_open(const uint8_t k[64], uint32_t id, uint32_t ver, const uint8_t *in, uint32_t n, uint8_t *dst){
    if(n > NVSEAL_MAX) return 0;
    aes256_ctx c; uint8_t m[4u + 16u + NVSEAL_MAX], t[16], d = 0;
    nvseal_tag(&c, k, id, ver, in, n, m, t);
    for(uint32_t i = 0; i < 16u; i++) d |= (uint8_t)(t[i] ^ in[16u + n + i]);
#ifdef NVSEAL_FAULT_TAG_UNCHECKED          /* fault injection (R-C3): a forged / altered blob opens; T11 must fail */
    d = 0;
#endif
    if(!d){ aes256_init(&c, k); aes256_ctr(&c, in, in + 16, dst, n); }
    aesfh_wipe(&c, sizeof c); aesfh_wipe(m, sizeof m); aesfh_wipe(t, sizeof t);
    return d == 0;
}
#endif

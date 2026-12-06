/* mlkem1024.c — CICADA's interface to the vendored ML-KEM-1024 (mlkem/, pqm4 "m4fstack"; see mlkem/PROVENANCE.md).
 * Includes the vendored kem.c so its static derandomised entry points can be called: the radio draws its own
 * health-tested entropy (gen_scalar32), and the ACVP vectors fix d, z and m. Adds the FIPS 203 input checks the vendored
 * code leaves to its caller. Compiled with -include mlkem_port/ns.h and -I mlkem_port, like the vendored files.
 * Fault injections for the `mlkemkat` gate (each must make its ACVP group fail): MLKEM_FAULT_SWAP_DZ,
 * MLKEM_FAULT_NO_EKCHECK, MLKEM_FAULT_NO_DKCHECK and MLKEM_FAULT_NO_REJECT, all here. */
#include "mlkem1024.h"
#include "kdf.h"                      /* aesfh_wipe */
#ifdef MLKEM_FAULT_NO_REJECT          /* kem.c's select (and only kem.c's: verify.c keeps the real one) always takes */
#undef cmov                           /* the re-derived key, so implicit rejection never happens                    */
#define cmov aesfh_mlkem_fault_cmov_always
#endif
#include "mlkem/kem.c"

_Static_assert(KYBER_PUBLICKEYBYTES == AESFH_MLKEM_EK && KYBER_SECRETKEYBYTES == AESFH_MLKEM_DK &&
               KYBER_CIPHERTEXTBYTES == AESFH_MLKEM_CT && KYBER_SSBYTES == AESFH_MLKEM_SS, "ML-KEM-1024 sizes");

/* pqm4's randomised API is renamed by ns.h and never called; if anything ever did call it, fault loudly rather than
 * hand back predictable bytes. --gc-sections drops it from the image while nothing references it. */
int randombytes(uint8_t *out, size_t outlen) { (void)out; (void)outlen; __builtin_trap(); }

#ifdef MLKEM_FAULT_NO_REJECT
void aesfh_mlkem_fault_cmov_always(unsigned char *r, const unsigned char *x, size_t len, unsigned char b) {
    (void)b; while (len--) *r++ = *x++;
}
#endif

int aesfh_mlkem_ek_check(const uint8_t ek[AESFH_MLKEM_EK]) {
    /* FIPS 203 §7.2: ByteEncode12(ByteDecode12(ek)) = ek over the 4 x 384 bytes of t-hat, i.e. every 12-bit
     * coefficient is below q. ek is public, so this need not be constant-time. */
    for (unsigned i = 0; i < KYBER_POLYVECBYTES; i += 3) {
        unsigned a = (unsigned)ek[i] | ((unsigned)(ek[i + 1] & 0x0Fu) << 8);
        unsigned b = ((unsigned)ek[i + 1] >> 4) | ((unsigned)ek[i + 2] << 4);
        if (a >= KYBER_Q || b >= KYBER_Q) return 0;
    }
    return 1;
}

_Static_assert(AESFH_MLKEM_DK_EK_OFF == KYBER_INDCPA_SECRETKEYBYTES, "ek's place in dk");
_Static_assert(AESFH_MLKEM_DK_HEK_OFF == KYBER_INDCPA_SECRETKEYBYTES + KYBER_PUBLICKEYBYTES, "H(ek)'s place in dk");
void aesfh_mlkem_h(uint8_t out[32], const uint8_t *in, size_t len) { hash_h(out, in, len); }

int aesfh_mlkem_dk_check(const uint8_t dk[AESFH_MLKEM_DK]) {
    /* FIPS 203 §7.3: H(ek), stored after the embedded ek, equals the hash of that ek. */
    uint8_t h[KYBER_SYMBYTES];
    const uint8_t *ek = dk + KYBER_INDCPA_SECRETKEYBYTES;
    hash_h(h, ek, KYBER_PUBLICKEYBYTES);
    uint8_t diff = 0;
    for (unsigned i = 0; i < KYBER_SYMBYTES; i++) diff |= (uint8_t)(h[i] ^ ek[KYBER_PUBLICKEYBYTES + i]);
    return diff == 0;
}

int aesfh_mlkem_keygen(uint8_t ek[AESFH_MLKEM_EK], uint8_t dk[AESFH_MLKEM_DK], const uint8_t d[32], const uint8_t z[32]) {
    uint8_t coins[2 * KYBER_SYMBYTES];
#ifndef MLKEM_FAULT_SWAP_DZ
    memcpy(coins, d, KYBER_SYMBYTES); memcpy(coins + KYBER_SYMBYTES, z, KYBER_SYMBYTES);
#else
    memcpy(coins, z, KYBER_SYMBYTES); memcpy(coins + KYBER_SYMBYTES, d, KYBER_SYMBYTES);
#endif
    crypto_kem_keypair_derand(ek, dk, coins);
    aesfh_wipe(coins, sizeof coins);
    return 0;
}

int aesfh_mlkem_encaps(uint8_t ct[AESFH_MLKEM_CT], uint8_t ss[AESFH_MLKEM_SS], const uint8_t ek[AESFH_MLKEM_EK],
                       const uint8_t m[32]) {
#ifndef MLKEM_FAULT_NO_EKCHECK
    if (!aesfh_mlkem_ek_check(ek)) { memset(ct, 0, AESFH_MLKEM_CT); memset(ss, 0, AESFH_MLKEM_SS); return -1; }
#endif
    crypto_kem_enc_derand(ct, ss, ek, m);
    return 0;
}

int aesfh_mlkem_decaps(uint8_t ss[AESFH_MLKEM_SS], const uint8_t ct[AESFH_MLKEM_CT], const uint8_t dk[AESFH_MLKEM_DK]) {
#ifndef MLKEM_FAULT_NO_DKCHECK
    if (!aesfh_mlkem_dk_check(dk)) { memset(ss, 0, AESFH_MLKEM_SS); return -1; }
#endif
    crypto_kem_dec(ss, ct, dk);
    return 0;
}

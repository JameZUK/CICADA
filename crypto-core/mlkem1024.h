/* mlkem1024.h — ML-KEM-1024 (FIPS 203) for the hybrid pairing: the derandomised key generation and encapsulation the
 * pairing needs (the radio supplies its own health-tested entropy), decapsulation with FIPS 203's implicit rejection,
 * and the two FIPS 203 input checks the vendored implementation (mlkem/, pqm4) leaves to its caller.
 * Target-only: the implementation is Cortex-M4 assembly and C, verified by the firmware gate `mlkemkat`, which runs these
 * objects under qemu-arm against NIST's ACVP vectors and against OpenSSL. */
#ifndef AESFH_MLKEM1024_H
#define AESFH_MLKEM1024_H
#include <stdint.h>
#include <stddef.h>

#define AESFH_MLKEM_EK  1568u   /* encapsulation key: 4 x 384 B of t-hat, then rho (32 B) */
#define AESFH_MLKEM_DK  3168u   /* decapsulation key: dk_PKE (1536) | ek (1568) | H(ek) (32) | z (32) */
#define AESFH_MLKEM_CT  1568u   /* ciphertext */
#define AESFH_MLKEM_SS    32u   /* shared secret */
#define AESFH_MLKEM_DK_EK_OFF  1536u   /* where ek sits inside dk */
#define AESFH_MLKEM_DK_HEK_OFF 3104u   /* where H(ek) sits inside dk: right after ek, so dk + 1536 is ek || H(ek) */

/* ML-KEM.KeyGen_internal(d, z): d seeds the key pair, z the implicit-rejection secret. Always 0. */
int aesfh_mlkem_keygen(uint8_t ek[AESFH_MLKEM_EK], uint8_t dk[AESFH_MLKEM_DK], const uint8_t d[32], const uint8_t z[32]);
/* ek may be dk + AESFH_MLKEM_DK_EK_OFF (the copy of ek that dk holds): the key pair is written to disjoint ranges and the
 * copy into dk is then onto itself. The pairing uses that to hold one buffer, not two (mlkemkat proves it identical). */

/* ML-KEM.Encaps_internal(ek, m) after the FIPS 203 §7.2 modulus check of ek. 0 = ct and ss written; -1 = ek refused
 * (a coefficient >= q): ct and ss are zeroed. An ek received over the air must go through here, never around it. */
int aesfh_mlkem_encaps(uint8_t ct[AESFH_MLKEM_CT], uint8_t ss[AESFH_MLKEM_SS], const uint8_t ek[AESFH_MLKEM_EK],
                       const uint8_t m[32]);

/* ML-KEM.Decaps_internal(dk, ct) after the FIPS 203 §7.3 hash check of dk. 0 = ss written (a modified ct gives the
 * implicit-rejection key, not an error: the caller learns of it only through key confirmation); -1 = dk refused. */
int aesfh_mlkem_decaps(uint8_t ss[AESFH_MLKEM_SS], const uint8_t ct[AESFH_MLKEM_CT], const uint8_t dk[AESFH_MLKEM_DK]);

/* The two input checks on their own: 1 = valid, 0 = refused. */
int aesfh_mlkem_ek_check(const uint8_t ek[AESFH_MLKEM_EK]);
int aesfh_mlkem_dk_check(const uint8_t dk[AESFH_MLKEM_DK]);
/* FIPS 203's H: SHA3-256. The hybrid pairing's transcript hashes H(ek), H(ct) and its blobs' RF trailers use it (#129). */
void aesfh_mlkem_h(uint8_t out[32], const uint8_t *in, size_t len);

#endif

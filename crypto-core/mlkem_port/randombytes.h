/* mlkem_port/randombytes.h — stands in for pqm4's randombytes.h, which the vendored kem.c includes. CICADA never calls
 * pqm4's randomised API (ns.h renames it); this declaration only lets kem.c compile. mlkem1024.c defines the function
 * as a trap, so a call that ever reached it would fault rather than return predictable bytes. */
#ifndef AESFH_MLKEM_RANDOMBYTES_H
#define AESFH_MLKEM_RANDOMBYTES_H
#include <stddef.h>
#include <stdint.h>
int randombytes(uint8_t *out, size_t outlen);
#endif

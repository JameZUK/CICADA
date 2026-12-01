/* SPAKE2 PAKE over edwards25519 — authenticated key agreement from a shared
 * low-entropy passphrase, over the air, with no certificates. (M,N = RFC 9382
 * edwards25519 constants.) Two radios whose operators agree a passphrase derive
 * the same 32-byte key; a wrong passphrase (or a passive eavesdropper) does not.
 *
 * Built on the KAT-verified ed25519 group ops. Note: this is a SPAKE2-style
 * construction verified by round-trip and negative tests (demo_spake2); it is
 * not checked against RFC 9382's wire/transcript test vectors. */
#ifndef SPAKE2_H
#define SPAKE2_H
#include <stdint.h>
#include <stddef.h>

typedef struct { uint8_t w[32]; uint8_t x[32]; uint8_t T[32]; } spake2_ctx;

/* role: 0 = side A (uses M), 1 = side B (uses N). `scalar` = a random 32-byte
 * value from a CSPRNG (reduced mod L internally). Fills ctx->T = the element to send. */
void spake2_start(spake2_ctx *c, int role, const uint8_t *pw, size_t pwlen,
                  const uint8_t scalar[32]);

/* Given the peer's element, derive the shared 32-byte key. Returns 0 on success,
 * -1 on a malformed peer element. */
int  spake2_finish(uint8_t shared_key[32], const spake2_ctx *c, int role,
                   const uint8_t peer_T[32]);

#endif

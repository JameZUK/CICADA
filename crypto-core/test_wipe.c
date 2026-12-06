/* test_wipe — the KDF primitives leave no key material in dead stack.
 *
 * HOW: run hkdf_sha256 in one frame, return, then read the SAME stack region from a sibling frame and search it for the
 * PRK (computed independently in main, whose frame sits above both). Callers already wipe their own copies; this proves
 * the primitive's copies (prk, T(i), the HMAC key schedule) are gone too. It is a residue scan, so it can only show a
 * leak, never prove absence in general — which is why the fault injection matters: built with -DKDF_FAULT_NO_WIPE the
 * same scan MUST find the PRK (the Makefile requires it), so a pass here is not a scan that never looks (R-C3). The
 * same holds for the SHA-256 schedule, the SPAKE2 refusal, the group unwrap, the join unwrap's plaintext and the control
 * subkeys below, each with its own fault injection. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "kdf.h"
#include "sha256.h"
#include "spake2.h"
#include "ed25519.h"
#include "kex.h"
#include "curve25519.h"
#include "aes256.h"
#include "control.h"
#include "pqpair.h"

static const uint8_t IKM[22] = { 0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,
                                 0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b };
static const uint8_t SALT[13] = { 0,1,2,3,4,5,6,7,8,9,10,11,12 };
static const uint8_t INFO[10] = { 0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9 };
static uint8_t g_okm[42], g_seen[8192];

__attribute__((noinline)) static void run(void) { hkdf_sha256(SALT, sizeof SALT, IKM, sizeof IKM, INFO, sizeof INFO, g_okm, sizeof g_okm); }
/* spake2_finish's REFUSAL path: a peer element that is not a point leaves after wQ = w*N was
 * computed (wQ is a function of the password). RFC 9382 N, copied so the test computes wQ independently of spake2.c. */
static const uint8_t RFC_N[32]={
 0xd3,0xbf,0xb5,0x18,0xf4,0x4f,0x34,0x30,0xf2,0x9d,0x0c,0x92,0xaf,0x50,0x38,0x65,
 0xa1,0xed,0x32,0x81,0xdc,0x69,0xb3,0x5d,0xd8,0x68,0xba,0x85,0xf8,0x86,0xc4,0xab};
static spake2_ctx g_pk; static uint8_t g_bad[32]; static int g_pk_rc;
__attribute__((noinline)) static void run_pake(void) { uint8_t sk[32]; g_pk_rc = spake2_finish(sk, &g_pk, 0, g_bad); }
/* the group unwrap's expanded AES schedules */
static uint8_t g_wrapped[AESFH_WRAP_LEN], g_mpriv[32], g_cpub[32], g_root_out[32]; static int g_unw_rc;
__attribute__((noinline)) static void run_unwrap(void) { g_unw_rc = aesfh_group_unwrap(g_root_out, g_wrapped, g_mpriv, g_cpub); }
/* the join unwrap: its plaintext copy (the net root) */
static uint8_t g_jwrap[AESFH_JOIN_LEN], g_jkp[32], g_jroot_out[32]; static uint16_t g_jidx; static int g_junw_rc;
__attribute__((noinline)) static void run_join_unwrap(void)
{ g_junw_rc = aesfh_join_unwrap(g_jroot_out, &g_jidx, g_jwrap, g_jkp, 0x5E551014u, 1u, 0x2A3B4Cu); }
/* aesfh_ctrl_build/open: the per-type mac/enc subkeys and the CMAC schedule (CTRL_WIPE) */
static uint8_t g_croot[32], g_cmsg[AESFH_CTRL_MAX], g_cpl[AESFH_CTRL_MAXPL]; static size_t g_cmlen; static int g_copen;
__attribute__((noinline)) static void run_ctrl_build(void)
{ const uint8_t pl[20] = "CICADA-wipe-payload"; g_cmlen = aesfh_ctrl_build(g_cmsg, g_croot, AESFH_CT_NAME, 7, 1234, pl, 20, 1); }
__attribute__((noinline)) static void run_ctrl_open(void)
{ uint8_t t, n; uint16_t ix; uint32_t ct, hw = 99999u;                 /* a replay: the open refuses after the CMAC */
  g_copen = aesfh_ctrl_open(g_cmsg, g_cmlen, g_croot, &t, &ix, &ct, g_cpl, &n, &hw); }
/* the hybrid pairing root (#129): its stacked ikm = k_spake | ss_kem */
static uint8_t g_pq_ss[32], g_pq_k[32], g_pq_t[32], g_pq_root[32];
__attribute__((noinline)) static void run_pqpair(void)
{ aesfh_pair_root_v4(g_pq_root, g_pq_t, g_pq_t, g_pq_t, g_pq_t, g_pq_k, g_pq_ss); }
__attribute__((noinline)) static void snap(void)
{
    volatile uint8_t probe[8192];                       /* the dead stack the call above just used */
    for (size_t i = 0; i < sizeof probe; i++) g_seen[i] = probe[i];
}
/* one HMAC-SHA256 expand step computed independently of kdf.c: T(i) = H(opad|H(ipad|prev|info|i)); returns inner too */
static void hmac3_host(const uint8_t k[64], const uint8_t *info, uint8_t out[32], uint8_t ctr, const uint8_t *prev,
                       uint8_t inner[32])
{
    uint8_t pad[64]; sha256_ctx c;
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    sha256_init(&c); sha256_update(&c, pad, 64); if (prev) sha256_update(&c, prev, 32);
    sha256_update(&c, info, sizeof INFO); sha256_update(&c, &ctr, 1); sha256_final(&c, inner);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    sha256_init(&c); sha256_update(&c, pad, 64); sha256_update(&c, inner, 32); sha256_final(&c, out);
}
static int find(const uint8_t *needle, size_t n)
{
    for (size_t i = 0; i + n <= sizeof g_seen; i++) if (memcmp(g_seen + i, needle, n) == 0) return 1;
    return 0;
}
int main(void)
{
    uint8_t prk[32];
    hmac_sha256(SALT, sizeof SALT, IKM, sizeof IKM, prk);           /* the PRK the call computes internally */
    run(); snap();
    /* also the SHA-256 message schedule. If block() left w[] and a..h in dead stack: each block overwrites the previous
     * one's w[], so the copy that SURVIVES is the last block of the last HMAC — the outer hash over
     * opad|inner, whose w[0..7] are the INNER hash as big-endian words (byte-reversed in memory) and whose a..h with the
     * output give the opad midstate (a key-equivalent). Recompute the expand's last inner hash, T(2)'s, and look for it. */
    uint8_t k[64] = {0}, t1[32], inner[32], ib[16]; sha256_ctx c;
    memcpy(k, prk, 32);
    hmac3_host(k, INFO, t1, 1, NULL, inner);            /* T(1); its inner hash is unused */
    hmac3_host(k, INFO, t1, 2, t1, inner);              /* T(2)'s inner hash = the last schedule words */
    (void)c;
    for (int i = 0; i < 16; i++) ib[i] = inner[(i & ~3) + 3 - (i & 3)];
    int lp = find(prk, 16), li = find(ib, 16), leak = lp | li;
    printf("PRK in dead stack after hkdf_sha256: %s\n", lp ? "FOUND (not wiped)" : "absent");
    printf("last HMAC inner hash (SHA-256 schedule words): %s\n", li ? "FOUND (block() not wiped)" : "absent");
    /* the SPAKE2 refusal path */
    { uint8_t x[32], wq[32]; for (int i = 0; i < 32; i++) x[i] = (uint8_t)(i * 7 + 1); x[31] &= 0x0f;
      spake2_start(&g_pk, 0, (const uint8_t*)"123456", 6, x);
      ed25519_scalarmult(wq, g_pk.w, RFC_N);
      int got = 0;
      for (int t = 0; t < 64 && !got; t++) {          /* a y that is not on the curve: point_sub refuses */
          for (int i = 0; i < 32; i++) g_bad[i] = (uint8_t)(t + 3 + i);
          run_pake(); if (g_pk_rc != 0) got = 1; }
      snap();
      int lw = got && find(wq, 16);
      printf("SPAKE2 refused element: %s; w*N in dead stack: %s\n", got ? "refused" : "NOT REFUSED (test broken)",
             lw ? "FOUND (refusal path not wiped)" : "absent");
      leak |= lw | !got; }
    /* the group unwrap: its KEK's expanded schedules (rk[32..47] — past the key bytes the caller wipes). The CTR and
     * CMAC schedules are built one after the other and may share stack, so either may be the one left: look for both. */
    { uint8_t cpriv[32], mpub[32], root[32], shared[32], okm[64]; aes256_ctx ek, mk;
      for (int i = 0; i < 32; i++) { cpriv[i] = (uint8_t)(0x40 + i); g_mpriv[i] = (uint8_t)(0x90 + 3 * i); root[i] = (uint8_t)(i ^ 0x5a); }
      aesfh_pubkey(g_cpub, cpriv); aesfh_pubkey(mpub, g_mpriv);
      aesfh_group_wrap(g_wrapped, root, cpriv, mpub);
      x25519(shared, g_mpriv, g_cpub);                                    /* the KEK, independently of kex.c */
      hkdf_sha256(NULL, 0, shared, 32, (const uint8_t*)"AESFH/group-wrap/v1", 19, okm, 64);
      aes256_init(&ek, okm); aes256_init(&mk, okm + 32);
      run_unwrap(); snap();
      int ok = (g_unw_rc == 1) && memcmp(g_root_out, root, 32) == 0, lk = find(ek.rk + 32, 16) || find(mk.rk + 32, 16);
      printf("group unwrap: %s; its expanded KEK schedule in dead stack: %s\n", ok ? "opens" : "DID NOT OPEN (test broken)",
             lk ? "FOUND (a schedule not wiped)" : "absent");
      leak |= lk | !ok; }
    /* the join unwrap: the root it opened must survive only in the caller's buffer, not in the dead frame */
    { uint8_t root[32];
      for (int i = 0; i < 32; i++) { g_jkp[i] = (uint8_t)(0x21 + 5 * i); root[i] = (uint8_t)(0xE1 ^ (i * 9)); }
      aesfh_join_wrap(g_jwrap, g_jkp, 0x5E551014u, 1u, 0x2A3B4Cu, root, 9u);
      run_join_unwrap(); snap();
      int ok = (g_junw_rc == 1) && memcmp(g_jroot_out, root, 32) == 0 && g_jidx == 9u;
      memset(g_jroot_out, 0, sizeof g_jroot_out);          /* the scan must not find the caller's own copy */
      int lk = find(root, 16);
      printf("join unwrap: %s; its plaintext root in dead stack: %s\n", ok ? "opens" : "DID NOT OPEN (test broken)",
             lk ? "FOUND (plaintext not wiped)" : "absent");
      leak |= lk | !ok; }
    /* control build + a refused open: neither leaves the per-type subkeys (HKDF "aesfh-ctrl-v1"|type) behind */
    { uint8_t info[14], okm[64]; for (int i = 0; i < 32; i++) g_croot[i] = (uint8_t)(0xC3 ^ (i * 5));
      memcpy(info, "aesfh-ctrl-v1", 13); info[13] = AESFH_CT_NAME;
      hkdf_sha256((const uint8_t*)"", 0, g_croot, 32, info, sizeof info, okm, sizeof okm);   /* independently of control.c */
      run_ctrl_build(); snap();
      int lb = g_cmlen == 0 || find(okm, 16) || find(okm + 32, 16);
      run_ctrl_open(); snap();
      int lo = g_copen != 0 || find(okm, 16) || find(okm + 32, 16);
      printf("control build: %s; control open (replay-refused): %s\n", lb ? "subkey FOUND in dead stack (or no message)" : "clean",
             lo ? "subkey FOUND in dead stack (or not refused)" : "clean");
      leak |= lb | lo; }
    /* the hybrid pairing root: the ML-KEM secret it copied into its ikm must not survive the call */
    { for (int i = 0; i < 32; i++) { g_pq_ss[i] = (uint8_t)(0x9D ^ (i * 7)); g_pq_k[i] = (uint8_t)(0x33 + i); g_pq_t[i] = (uint8_t)i; }
      run_pqpair(); snap();
      int lk = find(g_pq_ss, 16);
      printf("hybrid pairing root: its stacked ML-KEM secret in dead stack: %s\n", lk ? "FOUND (ikm not wiped)" : "absent");
      leak |= lk; }
    printf("%s\n", leak ? "SELFTEST FAILED" : "kdf wipe: no PRK residue");
    return leak;
}

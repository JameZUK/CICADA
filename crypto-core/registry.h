/* ============================================================================
 *  The net's member registry: control-plane index -> 24-bit DMR ID.
 *
 *  A net of more than two radios gives each member a dense 16-bit index at join (the sender index of every control
 *  message). The registry records which DMR ID holds which index, and `next`, the index the next joiner gets. It
 *  travels inside the plan object, so it moves with mastership.
 *
 *  The rules it enforces, each because something downstream depends on it:
 *    - grow-only: a member is never removed and `next` only rises, so an index, and the replay window receivers keep
 *      for it, is never handed to a second radio under one seed;
 *    - one index per DMR ID, and no DMR ID twice: the sender's DMR ID keys its voice, so two members with one ID
 *      would share keystream;
 *    - no two members share the LOW 16 BITS of their DMR ID: mastership compares that 16-bit field, so a clash there
 *      is two radios claiming one identity;
 *    - the low-16 values 0 and 0xFFFF are reserved (so DMR ID 0 is refused too), and an ID is at most 24 bits;
 *    - indices run 0..AESFH_REG_IDX_END-1, so `next` fits 16 bits and never reaches 0xFFFF, the "any radio" sentinel
 *      (AESFH_CALL_ANY in control.h).
 *  A merge of two registries (two masters while the net was split) is their union. A conflict — two IDs on one index,
 *  one ID on two indices, or a low-16 clash — is REPORTED and nothing is merged: which radio keeps the identity is a
 *  decision for the operator, never a silent pick.
 *
 *  Serialised for the plan object, little-endian like the rest of the plan, entries in increasing index order (one
 *  encoding per registry, so equal registries have equal digests):
 *    next(2) | n(2) | n x { index(2) | DMR ID(3) }                  -> 4 + 5n bytes
 *  Pure logic on caller-owned structs: no hardware, never blocks.
 * ========================================================================== */
#ifndef REGISTRY_H
#define REGISTRY_H
#include <stdint.h>
#include <stddef.h>

#define AESFH_REG_MAX      32u      /* members held (RAM: 6 B each); a full registry refuses a joiner */
#define AESFH_REG_IDX_END  0xFFFEu  /* indices 0..0xFFFD: `next` itself stays below 0xFFFF */
#define AESFH_REG_SER_LEN(n) (4u + 5u * (unsigned)(n))

typedef struct {
    uint16_t n;                     /* members held */
    uint16_t next;                  /* the index the next joiner gets; only rises */
    uint16_t idx[AESFH_REG_MAX];    /* strictly increasing */
    uint32_t id[AESFH_REG_MAX];     /* id[i] = the 24-bit DMR ID holding idx[i] */
} aesfh_reg_t;

enum { AESFH_REG_OK = 0,
       AESFH_REG_E_ID,              /* not a usable DMR ID: above 24 bits, or low 16 bits 0 or 0xFFFF */
       AESFH_REG_E_DUP,             /* the DMR ID is already a member */
       AESFH_REG_E_LOW16,           /* another member has the same low 16 bits */
       AESFH_REG_E_FULL,            /* AESFH_REG_MAX members already */
       AESFH_REG_E_IDX,             /* the index is out of range, or the index space is used up */
       AESFH_REG_E_TAKEN,           /* that index already belongs to a member */
       AESFH_REG_E_CONFLICT };      /* merge: the two registries disagree (see aesfh_reg_conflict) */

enum { AESFH_REG_C_IDX = 1,         /* one index, two DMR IDs */
       AESFH_REG_C_ID,              /* one DMR ID, two indices */
       AESFH_REG_C_LOW16 };         /* two DMR IDs with the same low 16 bits */
typedef struct {
    uint8_t  kind;                  /* AESFH_REG_C_* of the first conflict found */
    uint16_t count;                 /* conflicting pairs in all */
    uint16_t idx_a, idx_b;          /* a = the member in dst, b = the member in src */
    uint32_t id_a, id_b;
} aesfh_reg_conflict;

void     aesfh_reg_init(aesfh_reg_t *r);
/* May `dmr_id` join? AESFH_REG_OK, or the reason it may not. Changes nothing. */
int      aesfh_reg_check(const aesfh_reg_t *r, uint32_t dmr_id);
/* Admit `dmr_id` at index `next` (then next + 1); *idx_out = its index. AESFH_REG_OK, or why not (nothing changed). */
int      aesfh_reg_add(aesfh_reg_t *r, uint32_t dmr_id, uint16_t *idx_out);
/* Record `dmr_id` at a GIVEN index (an existing pair's roles, a grant learned from the master); `next` rises past it.
 * Same rules as add, plus AESFH_REG_E_TAKEN / AESFH_REG_E_IDX for the index. */
int      aesfh_reg_put(aesfh_reg_t *r, uint16_t idx, uint32_t dmr_id);
/* A forced take-over: skip `n` indices the old master may have granted unseen (saturates at the end of the space). */
void     aesfh_reg_skip(aesfh_reg_t *r, uint16_t n);
uint32_t aesfh_reg_id(const aesfh_reg_t *r, uint16_t idx);          /* the DMR ID at idx, 0 if none */
int      aesfh_reg_find(const aesfh_reg_t *r, uint32_t dmr_id);     /* the index of dmr_id, -1 if not a member */
/* dst |= src. AESFH_REG_OK (next = the larger of the two), AESFH_REG_E_CONFLICT (*c says which, when c is not NULL)
 * or AESFH_REG_E_FULL; on either refusal dst is unchanged. */
int      aesfh_reg_merge(aesfh_reg_t *dst, const aesfh_reg_t *src, aesfh_reg_conflict *c);
/* Bytes written (AESFH_REG_SER_LEN(n)), or 0 when `max` is too small. */
size_t   aesfh_reg_serialise(const aesfh_reg_t *r, uint8_t *out, size_t max);
/* Bytes consumed (`in` may continue past the registry), or 0 when malformed: n above AESFH_REG_MAX, truncated, indices
 * not strictly increasing or not below `next`, `next` past the index space, or any entry the rules above refuse.
 * On 0, *r is left empty: decode into a scratch registry and adopt it only on success. */
size_t   aesfh_reg_deserialise(aesfh_reg_t *r, const uint8_t *in, size_t len);

#endif

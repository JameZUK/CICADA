/* test_registry — the net's member registry (registry.h).
 *
 * What this proves:
 *   - admission: indices are handed out in order; a DMR ID already in the net, a clash in its low 16 bits with any
 *     member, the reserved low-16 values 0 and 0xFFFF and IDs above 24 bits are refused, and a refusal changes nothing;
 *   - the index space: `next` only rises (add, put, skip, merge), ends below 0xFFFF and refuses past its end;
 *   - merge: the union of two registries, the same either way round; each kind of conflict (two IDs on one index, one
 *     ID on two indices, a low-16 clash) is reported with both members and leaves dst unchanged, as does a full union;
 *   - the plan-object encoding: a pinned byte layout, a round trip, and a refusal of every malformed blob (each leaves
 *     the registry empty).
 * Fault injection (R-C3, the Makefile): each mutant must FAIL this test in its own check —
 *   AESFH_REG_FAULT_DUP_OK -> "dup:"        AESFH_REG_FAULT_LOW16_OK -> "low16:"   AESFH_REG_FAULT_RESERVED_OK -> "reserved:"
 *   AESFH_REG_FAULT_MERGE_SILENT -> "merge:"  AESFH_REG_FAULT_NEXT_FROM_SRC -> "grow:"  AESFH_REG_FAULT_DESER_LAX -> "deser:" */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "registry.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* equal registries serialise to equal bytes (the encoding is canonical) */
static int same(const aesfh_reg_t *a, const aesfh_reg_t *b)
{
    uint8_t x[AESFH_REG_SER_LEN(AESFH_REG_MAX)], y[AESFH_REG_SER_LEN(AESFH_REG_MAX)];
    size_t nx = aesfh_reg_serialise(a, x, sizeof x), ny = aesfh_reg_serialise(b, y, sizeof y);
    return nx && nx == ny && memcmp(x, y, nx) == 0;
}

#define ID_A 0x123456u
#define ID_B 0x2345ABu
#define ID_C 0x3456BCu

int main(void)
{
    aesfh_reg_t r, s, keep, m;
    uint16_t ix = 0x7777u;

    printf("admission:\n");
    aesfh_reg_init(&r);
    ck(r.n == 0u && r.next == 0u && aesfh_reg_id(&r, 0) == 0u && aesfh_reg_find(&r, ID_A) == -1, "an empty registry");
    ck(aesfh_reg_add(&r, ID_A, &ix) == AESFH_REG_OK && ix == 0u, "the first member gets index 0");
    ck(aesfh_reg_add(&r, ID_B, &ix) == AESFH_REG_OK && ix == 1u && r.next == 2u, "the second gets index 1, next = 2");
    ck(aesfh_reg_id(&r, 1) == ID_B && aesfh_reg_find(&r, ID_A) == 0 && aesfh_reg_id(&r, 2) == 0u, "lookups both ways");
    keep = r;
    ck(aesfh_reg_check(&r, ID_A) == AESFH_REG_E_DUP, "dup: check refuses an ID already in the net");
    ck(aesfh_reg_add(&r, ID_A, &ix) == AESFH_REG_E_DUP && same(&r, &keep), "dup: add refuses it and changes nothing");
    ck(aesfh_reg_put(&r, 9, ID_B) == AESFH_REG_E_DUP && same(&r, &keep), "dup: put refuses it at another index too");
    ck(aesfh_reg_check(&r, 0x993456u) == AESFH_REG_E_LOW16, "low16: an ID sharing a member's low 16 bits is refused");
    ck(aesfh_reg_add(&r, 0x013456u, &ix) == AESFH_REG_E_LOW16 && same(&r, &keep), "low16: add refuses it, nothing changes");
    ck(aesfh_reg_check(&r, 0u) == AESFH_REG_E_ID, "reserved: DMR ID 0 is refused");
    ck(aesfh_reg_check(&r, 0x120000u) == AESFH_REG_E_ID, "reserved: low 16 bits 0x0000 are refused");
    ck(aesfh_reg_check(&r, 0x12FFFFu) == AESFH_REG_E_ID, "reserved: low 16 bits 0xFFFF are refused");
    ck(aesfh_reg_check(&r, 0x1000001u) == AESFH_REG_E_ID, "reserved: an ID above 24 bits is refused");
    ck(aesfh_reg_add(&r, 0xABFFFFu, &ix) == AESFH_REG_E_ID && same(&r, &keep), "reserved: add refuses it, nothing changes");
    ck(aesfh_reg_check(&r, 0xFFFFFEu) == AESFH_REG_OK && aesfh_reg_check(&r, 0x000001u) == AESFH_REG_OK,
       "the extremes 0x000001 and 0xFFFFFE are usable");
    { unsigned i; int all = 1;
      aesfh_reg_init(&m);
      for (i = 0; i < AESFH_REG_MAX; i++) if (aesfh_reg_add(&m, 0x100001u + i, &ix) != AESFH_REG_OK || ix != i) all = 0;
      ck(all, "32 members get indices 0..31");
      ck(aesfh_reg_add(&m, 0x200101u, &ix) == AESFH_REG_E_FULL && m.n == AESFH_REG_MAX, "a 33rd is refused: full"); }

    printf("the index space:\n");
    aesfh_reg_init(&m);
    ck(aesfh_reg_put(&m, 0, ID_A) == AESFH_REG_OK && aesfh_reg_put(&m, 1, ID_B) == AESFH_REG_OK && m.next == 2u,
       "an existing pair keeps its roles: index 0 and 1, next = 2");
    ck(aesfh_reg_put(&m, 1, ID_C) == AESFH_REG_E_TAKEN, "put refuses an index that is taken");
    ck(aesfh_reg_put(&m, 7, ID_C) == AESFH_REG_OK && m.next == 8u, "grow: put at index 7 moves next past it");
    ck(aesfh_reg_add(&m, 0x4567CDu, &ix) == AESFH_REG_OK && ix == 8u, "grow: the next joiner gets 8, never a gap below");
    aesfh_reg_skip(&m, 100u);
    ck(m.next == 109u, "grow: a take-over skips ahead");
    aesfh_reg_skip(&m, 0xFFFFu);
    ck(m.next == AESFH_REG_IDX_END, "grow: skip saturates at the end of the space");
    ck(aesfh_reg_add(&m, 0x5678DEu, &ix) == AESFH_REG_E_IDX && aesfh_reg_check(&m, 0x5678DEu) == AESFH_REG_E_IDX,
       "a used-up index space refuses a joiner");
    ck(aesfh_reg_put(&m, AESFH_REG_IDX_END, 0x5678DEu) == AESFH_REG_E_IDX, "put refuses an index past the space");
    aesfh_reg_init(&m); m.next = (uint16_t)(AESFH_REG_IDX_END - 1u);
    ck(aesfh_reg_add(&m, ID_A, &ix) == AESFH_REG_OK && ix == 0xFFFDu && m.next == 0xFFFEu,
       "the last index is 0xFFFD; next ends at 0xFFFE, never 0xFFFF");

    printf("merge:\n");
    aesfh_reg_init(&r); aesfh_reg_put(&r, 0, ID_A); aesfh_reg_put(&r, 1, ID_B);              /* master 1 */
    aesfh_reg_init(&s); aesfh_reg_put(&s, 0, ID_A); aesfh_reg_put(&s, 2, ID_C); s.next = 5u;  /* master 2, skipped */
    { aesfh_reg_t u = r, v = s; aesfh_reg_conflict c;
      ck(aesfh_reg_merge(&u, &s, &c) == AESFH_REG_OK && u.n == 3u && aesfh_reg_id(&u, 2) == ID_C && u.next == 5u,
         "merge: the union of {0:A,1:B} and {0:A,2:C}, next = the larger");
      ck(aesfh_reg_merge(&v, &r, &c) == AESFH_REG_OK && same(&u, &v), "merge: the same union either way round");
      keep = u;
      ck(aesfh_reg_merge(&u, &u, &c) == AESFH_REG_OK && same(&u, &keep), "merge: with itself changes nothing"); }
    { aesfh_reg_t u = r, v; aesfh_reg_conflict c; memset(&c, 0, sizeof c);
      aesfh_reg_init(&v); aesfh_reg_put(&v, 1, ID_C);                                     /* index 1: B here, C there */
      keep = u;
      ck(aesfh_reg_merge(&u, &v, &c) == AESFH_REG_E_CONFLICT && c.kind == AESFH_REG_C_IDX && c.idx_a == 1u
         && c.idx_b == 1u && c.id_a == ID_B && c.id_b == ID_C && c.count == 1u,
         "merge: two IDs on one index are reported, with both members");
      ck(same(&u, &keep), "merge: ...and nothing is merged");
      aesfh_reg_init(&v); aesfh_reg_put(&v, 4, ID_B);                                     /* B at 1 here, at 4 there */
      memset(&c, 0, sizeof c);
      ck(aesfh_reg_merge(&u, &v, &c) == AESFH_REG_E_CONFLICT && c.kind == AESFH_REG_C_ID && c.idx_a == 1u
         && c.idx_b == 4u && c.id_a == ID_B && c.id_b == ID_B && same(&u, &keep),
         "merge: one ID on two indices is reported, nothing merged");
      aesfh_reg_init(&v); aesfh_reg_put(&v, 6, 0x773456u);                                /* low 16 of A, another ID */
      memset(&c, 0, sizeof c);
      ck(aesfh_reg_merge(&u, &v, &c) == AESFH_REG_E_CONFLICT && c.kind == AESFH_REG_C_LOW16 && c.id_a == ID_A
         && c.id_b == 0x773456u && same(&u, &keep), "merge: a low-16 clash across the two is reported, nothing merged");
      aesfh_reg_init(&v); aesfh_reg_put(&v, 1, ID_C); aesfh_reg_put(&v, 3, ID_A);           /* two conflicts at once */
      memset(&c, 0, sizeof c);
      ck(aesfh_reg_merge(&u, &v, &c) == AESFH_REG_E_CONFLICT && c.count == 2u && same(&u, &keep),
         "merge: every conflicting pair is counted");
      ck(aesfh_reg_merge(&u, &v, NULL) == AESFH_REG_E_CONFLICT && same(&u, &keep), "merge: a NULL report still refuses"); }
    { aesfh_reg_t u, v; unsigned i; aesfh_reg_conflict c;
      aesfh_reg_init(&u); aesfh_reg_init(&v);
      for (i = 0; i < 20u; i++) aesfh_reg_put(&u, (uint16_t)i, 0x100001u + i);
      for (i = 0; i < 20u; i++) aesfh_reg_put(&v, (uint16_t)(100u + i), 0x200101u + i);
      keep = u;
      ck(aesfh_reg_merge(&u, &v, &c) == AESFH_REG_E_FULL && same(&u, &keep), "a union above 32 members is refused whole"); }
    { aesfh_reg_t u = r, v; aesfh_reg_conflict c;
      aesfh_reg_init(&v); aesfh_reg_put(&v, 0, ID_A);                                     /* an older copy: next = 1 */
      ck(aesfh_reg_merge(&u, &v, &c) == AESFH_REG_OK && u.next == 2u, "grow: merging an older registry keeps next");
      ck(aesfh_reg_add(&u, ID_C, &ix) == AESFH_REG_OK && ix == 2u, "grow: ...so index 1 is not handed out twice"); }

    printf("the plan-object encoding:\n");
    { uint8_t b[64]; static const uint8_t want[] = { 0x02,0x00, 0x02,0x00, 0x00,0x00,0x56,0x34,0x12, 0x01,0x00,0xAB,0x45,0x23 };
      size_t n = aesfh_reg_serialise(&r, b, sizeof b);
      ck(n == sizeof want && memcmp(b, want, n) == 0, "deser: the pinned layout next | n | {index | DMR ID}, little-endian");
      ck(aesfh_reg_serialise(&r, b, n - 1u) == 0u, "a buffer one byte short is refused");
      b[n] = 0xEE;                                                                       /* the plan continues */
      ck(aesfh_reg_deserialise(&m, b, n + 1u) == n && same(&m, &r), "deser: a round trip, consuming only its bytes");
      { aesfh_reg_t u = r; aesfh_reg_skip(&u, 40u); aesfh_reg_put(&u, 30, ID_C);
        n = aesfh_reg_serialise(&u, b, sizeof b);
        ck(aesfh_reg_deserialise(&m, b, n) == n && same(&m, &u) && m.next == 42u, "deser: next above the members survives"); } }
    /* malformed blobs: each must be refused and leave the registry empty */
    { struct { const char *what; uint8_t b[24]; unsigned len; } bad[] = {
        { "deser: truncated header",                    { 2,0, 1 }, 3 },
        { "deser: truncated entry",                     { 2,0, 1,0, 0,0,0x56,0x34 }, 8 },
        { "deser: n above 32",                          { 2,0, 33,0 }, 4 },
        { "deser: next past the index space",           { 0xFF,0xFF, 0,0 }, 4 },
        { "deser: an index at or above next",           { 1,0, 1,0, 1,0,0x56,0x34,0x12 }, 9 },
        { "deser: indices out of order",                { 3,0, 2,0, 2,0,0x56,0x34,0x12, 1,0,0xAB,0x45,0x23 }, 14 },
        { "deser: one index twice",                     { 3,0, 2,0, 1,0,0x56,0x34,0x12, 1,0,0xAB,0x45,0x23 }, 14 },
        { "deser: one DMR ID twice",                    { 3,0, 2,0, 0,0,0x56,0x34,0x12, 1,0,0x56,0x34,0x12 }, 14 },
        { "deser: a low-16 clash",                      { 3,0, 2,0, 0,0,0x56,0x34,0x12, 1,0,0x56,0x34,0x77 }, 14 },
        { "deser: a reserved DMR ID",                   { 3,0, 1,0, 0,0,0xFF,0xFF,0x12 }, 9 } };
      unsigned i;
      for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
          m = r;
          ck(aesfh_reg_deserialise(&m, bad[i].b, bad[i].len) == 0u && m.n == 0u && m.next == 0u, bad[i].what);
      } }

    printf("%s\n", fails ? "SELFTEST FAILED" : "registry: all checks pass");
    return fails != 0;
}

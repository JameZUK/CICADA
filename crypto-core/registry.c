/* The net's member registry (registry.h): admission rules, the index space, merge and the plan-object encoding.
 * One insertion routine (aesfh_reg_put) holds every rule; add, merge and deserialise all go through it, so the
 * registry they build cannot differ in what it allows. Pure logic on caller-owned structs: never blocks. */
#include "registry.h"
#include <string.h>

void aesfh_reg_init(aesfh_reg_t *r) { memset(r, 0, sizeof *r); }

/* The ID rules, without the index: OK, or the first reason it is refused (a duplicate is reported as such, not as
 * the low-16 clash it also is). */
static int reg_admit(const aesfh_reg_t *r, uint32_t dmr_id)
{
    uint32_t lo = dmr_id & 0xFFFFu;
    unsigned i; int clash = 0;
#ifndef AESFH_REG_FAULT_RESERVED_OK       /* fault injection (R-C3): reserved and oversize IDs admitted */
    if (dmr_id > 0xFFFFFFu || lo == 0u || lo == 0xFFFFu) return AESFH_REG_E_ID;
#endif
    for (i = 0; i < r->n; i++) {
#ifndef AESFH_REG_FAULT_DUP_OK            /* fault injection (R-C3): a DMR ID already in the net admitted again */
        if (r->id[i] == dmr_id) return AESFH_REG_E_DUP;
#endif
        if ((r->id[i] & 0xFFFFu) == lo && r->id[i] != dmr_id) clash = 1;
    }
#ifdef AESFH_REG_FAULT_LOW16_OK           /* fault injection (R-C3): a low-16 clash admitted */
    clash = 0;
#endif
    if (clash) return AESFH_REG_E_LOW16;
    return r->n >= AESFH_REG_MAX ? AESFH_REG_E_FULL : AESFH_REG_OK;
}

int aesfh_reg_check(const aesfh_reg_t *r, uint32_t dmr_id)
{
    int e = reg_admit(r, dmr_id);
    if (e == AESFH_REG_OK && r->next >= AESFH_REG_IDX_END) e = AESFH_REG_E_IDX;
    return e;
}

int aesfh_reg_put(aesfh_reg_t *r, uint16_t idx, uint32_t dmr_id)
{
    unsigned i, j;
    int e = reg_admit(r, dmr_id);
    if (e) return e;
    if (idx >= AESFH_REG_IDX_END) return AESFH_REG_E_IDX;
    for (i = 0; i < r->n && r->idx[i] < idx; i++) {}
    if (i < r->n && r->idx[i] == idx) return AESFH_REG_E_TAKEN;
    for (j = r->n; j > i; j--) { r->idx[j] = r->idx[j - 1]; r->id[j] = r->id[j - 1]; }   /* keep the order */
    r->idx[i] = idx; r->id[i] = dmr_id; r->n++;
    if (idx >= r->next) r->next = (uint16_t)(idx + 1u);
    return AESFH_REG_OK;
}

int aesfh_reg_add(aesfh_reg_t *r, uint32_t dmr_id, uint16_t *idx_out)
{
    uint16_t idx = r->next;
    int e = aesfh_reg_put(r, idx, dmr_id);          /* next is above every member, so the index is free */
    if (e == AESFH_REG_OK && idx_out) *idx_out = idx;
    return e;
}

void aesfh_reg_skip(aesfh_reg_t *r, uint16_t n)
{
    uint32_t v = (uint32_t)r->next + n;
    r->next = (uint16_t)(v > AESFH_REG_IDX_END ? AESFH_REG_IDX_END : v);
}

uint32_t aesfh_reg_id(const aesfh_reg_t *r, uint16_t idx)
{
    unsigned i;
    for (i = 0; i < r->n; i++) if (r->idx[i] == idx) return r->id[i];
    return 0u;
}

int aesfh_reg_find(const aesfh_reg_t *r, uint32_t dmr_id)
{
    unsigned i;
    for (i = 0; i < r->n; i++) if (r->id[i] == dmr_id) return r->idx[i];
    return -1;
}

int aesfh_reg_merge(aesfh_reg_t *dst, const aesfh_reg_t *src, aesfh_reg_conflict *c)
{
    unsigned i, j, add = 0, nc = 0;
    /* pass 1, nothing written: every pair (dst member, src member) must agree. Both registries hold the rules
     * internally, so a union that agrees pairwise holds them too. */
    for (i = 0; i < src->n; i++) {
        int known = 0;
        for (j = 0; j < dst->n; j++) {
            uint8_t k = 0;
            if (dst->idx[j] == src->idx[i] && dst->id[j] == src->id[i]) { known = 1; continue; }
            if (dst->idx[j] == src->idx[i])                              k = AESFH_REG_C_IDX;
            else if (dst->id[j] == src->id[i])                           k = AESFH_REG_C_ID;
            else if (((dst->id[j] ^ src->id[i]) & 0xFFFFu) == 0u)        k = AESFH_REG_C_LOW16;
            if (!k) continue;
            if (!nc && c) { c->kind = k; c->idx_a = dst->idx[j]; c->id_a = dst->id[j];
                            c->idx_b = src->idx[i]; c->id_b = src->id[i]; }
            nc++;
        }
        if (!known) add++;
    }
#ifdef AESFH_REG_FAULT_MERGE_SILENT       /* fault injection (R-C3): conflicts resolved silently (dst's entry wins) */
    nc = 0;
#endif
    if (nc) { if (c) c->count = (uint16_t)nc; return AESFH_REG_E_CONFLICT; }
    if (dst->n + add > AESFH_REG_MAX) return AESFH_REG_E_FULL;
    /* pass 2: insert what dst lacks (an entry it already has is refused by put as a duplicate, which is the skip) */
    for (i = 0; i < src->n; i++) (void)aesfh_reg_put(dst, src->idx[i], src->id[i]);
#ifdef AESFH_REG_FAULT_NEXT_FROM_SRC      /* fault injection (R-C3): next taken from src, so it can go back */
    dst->next = src->next;
#else
    if (src->next > dst->next) dst->next = src->next;
#endif
    return AESFH_REG_OK;
}

size_t aesfh_reg_serialise(const aesfh_reg_t *r, uint8_t *out, size_t max)
{
    size_t k = 0;
    unsigned i;
    if (max < AESFH_REG_SER_LEN(r->n)) return 0;
    out[k++] = (uint8_t)r->next; out[k++] = (uint8_t)(r->next >> 8);
    out[k++] = (uint8_t)r->n;    out[k++] = (uint8_t)(r->n >> 8);
    for (i = 0; i < r->n; i++) {
        out[k++] = (uint8_t)r->idx[i]; out[k++] = (uint8_t)(r->idx[i] >> 8);
        out[k++] = (uint8_t)r->id[i];  out[k++] = (uint8_t)(r->id[i] >> 8); out[k++] = (uint8_t)(r->id[i] >> 16);
    }
    return k;
}

size_t aesfh_reg_deserialise(aesfh_reg_t *r, const uint8_t *in, size_t len)
{
    unsigned i, n, next;
    aesfh_reg_init(r);
    if (len < 4u) return 0;
    next = (unsigned)in[0] | ((unsigned)in[1] << 8);
    n    = (unsigned)in[2] | ((unsigned)in[3] << 8);
    if (n > AESFH_REG_MAX || len < AESFH_REG_SER_LEN(n)) return 0;
#ifndef AESFH_REG_FAULT_DESER_LAX         /* fault injection (R-C3): the canonical-form checks skipped */
    if (next > AESFH_REG_IDX_END) return 0;
#endif
    for (i = 0; i < n; i++) {
        const uint8_t *e = in + 4u + 5u * i;
        unsigned idx = (unsigned)e[0] | ((unsigned)e[1] << 8);
        uint32_t id = (uint32_t)e[2] | ((uint32_t)e[3] << 8) | ((uint32_t)e[4] << 16);
#ifndef AESFH_REG_FAULT_DESER_LAX
        if (idx >= next || (i && idx <= r->idx[i - 1])) { aesfh_reg_init(r); return 0; }   /* one encoding only */
#endif
        if (aesfh_reg_put(r, (uint16_t)idx, id) != AESFH_REG_OK) { aesfh_reg_init(r); return 0; }
    }
    if (next > r->next) r->next = (uint16_t)next;
    return AESFH_REG_SER_LEN(n);
}

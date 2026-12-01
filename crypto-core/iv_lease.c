/* The v3 over-counter lease log (iv_lease.h): scan, plan and commit records on two A/B flash pages through the
 * caller's io callbacks, and the over counter built on it. No I/O of its own and no libc. */
#include "iv_lease.h"

#define ERASED 0xFFFFFFFFu

static int page_ok(const uint32_t *p)
{
    return p[0] == AESFH_LEASE_MAGIC && p[1] == (uint32_t)~AESFH_LEASE_MAGIC;
}

/* Scan one page: its maximum valid record and its first free slot. Returns 1 if a record was found. */
static int scan_page(const uint32_t *p, uint32_t words, uint32_t *hi, uint8_t *role, uint32_t *next)
{
    uint32_t n = aesfh_lease_nslots(words), best = 0, used = 0;
    uint8_t  brole = 0;
    int      any = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t a = p[AESFH_LEASE_HDR_WORDS + 2u * i], b = p[AESFH_LEASE_HDR_WORDS + 2u * i + 1u];
        if (a == ERASED && b == ERASED) continue;
        used = i + 1u;                               /* never append over a written (even torn) word */
        if (a == ERASED || b != (uint32_t)~a) continue;
        uint32_t h = a & AESFH_LEASE_HI_MASK;
#ifndef AESFH_LEASE_FAULT_NOLIMIT                   /* fault injection (R-C3): accept an impossible hi */
        if ((a & ~(AESFH_LEASE_HI_MASK | 0xC0000000u)) || h > AESFH_LEASE_OVER_LIMIT) continue;
#endif
#ifndef AESFH_LEASE_FAULT_NOROLESET                 /* fault injection (R-C3): drop the assigned bit */
        if (!any || h > best) { best = h; brole = (uint8_t)((a >> 31) | (((a >> 30) & 1u) << 1)); any = 1; }
#else
        if (!any || h > best) { best = h; brole = (uint8_t)(a >> 31); any = 1; }
#endif
    }
    *hi = best; *role = brole; *next = used;
    return any;
}

void aesfh_lease_scan(const uint32_t *pa, const uint32_t *pb, uint32_t words, aesfh_lease_state *st)
{
    const uint32_t *pg[2] = { pa, pb };
    uint32_t hi[2] = { 0, 0 }, nx[2] = { 0, 0 };
    uint8_t  ro[2] = { 0, 0 }, ok[2], has[2] = { 0, 0 };
    for (int k = 0; k < 2; k++) {
        ok[k] = (uint8_t)page_ok(pg[k]);
        if (ok[k]) has[k] = (uint8_t)scan_page(pg[k], words, &hi[k], &ro[k], &nx[k]);
    }
    int a;
    if (has[0] && has[1]) a = (hi[1] > hi[0]) ? 1 : 0;
    else if (has[0] || has[1]) a = has[1] ? 1 : 0;
    else a = (!ok[0] && ok[1]) ? 1 : 0;              /* no records: prefer a page that already has a header */
    st->found     = (uint8_t)(has[0] || has[1]);
    st->hi        = st->found ? hi[a] : 0u;
    st->role      = st->found ? ro[a] : 0u;
    st->active    = (uint8_t)a;
    st->active_ok = ok[a];
#ifdef AESFH_LEASE_FAULT_PAGEMAX                     /* fault injection (R-C3): trust page A regardless */
    st->active = 0; st->hi = hi[0]; st->role = ro[0]; st->active_ok = ok[0]; st->found = has[0];
    a = 0;
#endif
    st->next      = ok[a] ? nx[a] : aesfh_lease_nslots(words);
}

aesfh_lease_plan aesfh_lease_next(const aesfh_lease_state *st, uint32_t words)
{
    aesfh_lease_plan pl;
    if (st->active_ok && st->next < aesfh_lease_nslots(words)) {
        pl.page = st->active; pl.erase_page = 0xFFu; pl.slot = st->next;
    } else {
        /* Full, or no valid log page at all. Restart on the OTHER page when the active one holds the
         * maximum (it must survive the erase); with no records anywhere, the active page is free. */
        uint8_t other = st->found ? (uint8_t)(st->active ^ 1u) : st->active;
        pl.page = other; pl.erase_page = other; pl.slot = 0;
    }
    return pl;
}

int aesfh_lease_commit(const aesfh_lease_io *io, uint32_t hi, uint8_t role)
{
    aesfh_lease_state st;
    aesfh_lease_scan(io->page(io->ctx, 0), io->page(io->ctx, 1), io->words, &st);
    aesfh_lease_plan pl = aesfh_lease_next(&st, io->words);
    if (pl.erase_page != 0xFFu) {
        static const uint32_t hdr[2] = { AESFH_LEASE_MAGIC, (uint32_t)~AESFH_LEASE_MAGIC };
        if (!io->erase(io->ctx, pl.erase_page)) return 0;
        if (!io->program(io->ctx, pl.erase_page, 0, hdr, 2)) return 0;
    }
    uint32_t v = aesfh_lease_rec(hi, role);
    uint32_t rec[2] = { v, ~v };
    if (!io->program(io->ctx, pl.page, AESFH_LEASE_HDR_WORDS + 2u * pl.slot, rec, 2)) return 0;
    aesfh_lease_scan(io->page(io->ctx, 0), io->page(io->ctx, 1), io->words, &st);
    return st.found && st.hi == (hi & AESFH_LEASE_HI_MASK) && st.role == (role & 3u);
}

void aesfh_overctr_boot(aesfh_overctr *c, const aesfh_lease_io *io)
{
    aesfh_lease_state st;
    aesfh_lease_scan(io->page(io->ctx, 0), io->page(io->ctx, 1), io->words, &st);
    c->over = st.hi;          /* resume ABOVE every over the previous boots may have used */
    c->hi   = st.hi;          /* nothing reserved yet in this boot                          */
    c->role = st.role;
}

int aesfh_overctr_reserve_n(aesfh_overctr *c, const aesfh_lease_io *io, uint32_t n)
{
#ifndef AESFH_OVERCTR_FAULT_NOPERSIST              /* fault injection (R-C3): skip the lease (reuse) */
    if (n == 0u) n = 1u;
#ifdef AESFH_OVERCTR_FAULT_RESERVE_ONE             /* fault injection (R-C3): always reserve one */
    n = 1u;
#endif
    if (n > AESFH_LEASE_OVER_LIMIT || c->over > AESFH_LEASE_OVER_LIMIT - n) return 0;   /* the n indices must all exist */
    if (c->over + n > c->hi) {
        uint32_t nh = c->over + (n > AESFH_OVERCTR_LEASE ? n : AESFH_OVERCTR_LEASE);
        if (nh > AESFH_LEASE_OVER_LIMIT) nh = AESFH_LEASE_OVER_LIMIT;
        if (!aesfh_lease_commit(io, nh, c->role)) return 0;
        c->hi = nh;
    }
#else
    (void)c; (void)io; (void)n;
#endif
    return 1;
}

int aesfh_overctr_reserve(aesfh_overctr *c, const aesfh_lease_io *io)
{
    return aesfh_overctr_reserve_n(c, io, 1u);
}

int aesfh_overctr_take(aesfh_overctr *c, const aesfh_lease_io *io, uint32_t *over)
{
    int ok = aesfh_overctr_reserve(c, io);
    *over = c->over++;
    return ok;
}

int aesfh_overctr_put_role(aesfh_overctr *c, const aesfh_lease_io *io, uint8_t raw)
{
    /* Records must strictly increase hi; reserve one more index so a role change is its own record. */
    uint32_t base = (c->hi > c->over) ? c->hi : c->over;
    if (base >= AESFH_LEASE_OVER_LIMIT) return 0;
    uint8_t r = (uint8_t)(raw & 3u);
    if (!aesfh_lease_commit(io, base + 1u, r)) return 0;
    c->role = r;
    c->hi   = base + 1u;
    return 1;
}

int aesfh_overctr_set_role(aesfh_overctr *c, const aesfh_lease_io *io, uint8_t role)
{
    return aesfh_overctr_put_role(c, io, (uint8_t)((role & 1u) | AESFH_ROLE_SET));
}

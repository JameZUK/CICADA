/* fec.c — Reed–Solomon erasure coding over GF(2^8) for the data transport (#146): fec.h says what the code is, why it is
 * erasure-only, and which independent library it matches. */
#include "fec.h"

/* ── GF(2^8), primitive polynomial 0x11d ─────────────────────────────────────────────────────────────────────────── */
uint8_t aesfh_gf_mul(uint8_t a, uint8_t b)
{
    unsigned r = 0u, x = a, y = b;
    while (y) {
        if (y & 1u) r ^= x;
        y >>= 1;
        x <<= 1;
        if (x & 0x100u) x ^= 0x11du;
    }
    return (uint8_t)r;
}

static uint8_t gf_pow(uint8_t b, unsigned e)
{
    uint8_t r = 1u;
    while (e) {
        if (e & 1u) r = aesfh_gf_mul(r, b);
        b = aesfh_gf_mul(b, b);
        e >>= 1;
    }
    return r;
}
uint8_t aesfh_gf_pow2(unsigned e) { return gf_pow(2u, e % 255u); }
uint8_t aesfh_gf_inv(uint8_t a) { return a ? gf_pow(a, 254u) : 0u; }

static int rs_params_ok(unsigned k, unsigned nsym, unsigned width)
{
    return k >= 1u && nsym >= 1u && nsym <= AESFH_RS_MAXSYM && k + nsym <= AESFH_RS_MAXN
        && width >= 1u && width <= AESFH_RS_MAXW;
}

/* The generator polynomial g(x) = (x - a^0)(x - a^1)...(x - a^(nsym-1)), highest degree first (g[0] = 1), as reedsolo's
 * rs_generator_poly(nsym, fcr=0, generator=2) builds it. */
static void rs_gen(uint8_t *g, unsigned nsym)
{
    unsigned i, j;
    g[0] = 1u;
    for (i = 0; i < nsym; i++) {
#ifndef FEC_FAULT_ROOT_OFFSET            /* R-C3: roots a^1..a^nsym (fcr = 1) -> test_fec's reedsolo KATs FAIL */
        const uint8_t a = aesfh_gf_pow2(i);
#else
        const uint8_t a = aesfh_gf_pow2(i + 1u);
#endif
        g[i + 1u] = aesfh_gf_mul(g[i], a);
        for (j = i; j >= 1u; j--) g[j] = (uint8_t)(g[j] ^ aesfh_gf_mul(g[j - 1u], a));
    }
}

/* ── Encode: per column, the remainder of m(x)*x^nsym divided by g(x) — reedsolo's rs_simple_encode_msg, with the
 * running remainder held in nsym bytes instead of the whole codeword. ─────────────────────────────────────────── */
int aesfh_rs_encode(const uint8_t *data, unsigned k, unsigned dstride, unsigned width,
                    uint8_t *parity, unsigned nsym, unsigned pstride)
{
    return aesfh_rs_encode_rows(data, k, dstride, width, nsym, 0u, nsym, parity, pstride);
}

int aesfh_rs_encode_rows(const uint8_t *data, unsigned k, unsigned dstride, unsigned width, unsigned nsym,
                         unsigned first, unsigned count, uint8_t *parity, unsigned pstride)
{
    uint8_t g[AESFH_RS_MAXSYM + 1u], reg[AESFH_RS_MAXSYM];
    unsigned c, i, t;
    if (!rs_params_ok(k, nsym, width) || !data || !parity || count == 0u || first >= nsym || count > nsym - first)
        return -1;
    rs_gen(g, nsym);
    for (c = 0; c < width; c++) {
        for (t = 0; t < nsym; t++) reg[t] = 0u;
        for (i = 0; i < k; i++) {
            const uint8_t coef = (uint8_t)(data[i * dstride + c] ^ reg[0]);
            for (t = 0; t + 1u < nsym; t++) reg[t] = reg[t + 1u];
            reg[nsym - 1u] = 0u;
            if (coef)
                for (t = 1; t <= nsym; t++) reg[t - 1u] = (uint8_t)(reg[t - 1u] ^ aesfh_gf_mul(g[t], coef));
        }
        for (t = 0; t < count; t++) {
#ifndef FEC_FAULT_PARITY_ROW             /* R-C3: parity row p written at row p+1 -> test_fec's KATs FAIL */
            parity[t * pstride + c] = reg[first + t];
#else
            parity[((t + 1u) % count) * pstride + c] = reg[first + t];
#endif
        }
    }
    return 0;
}

/* ── Erasure decode (Forney). Position pos is the coefficient of x^(n-1-pos), so its locator is X = a^(n-1-pos).
 *   syndromes   S_j = r(a^j) = sum over held positions of r[pos] * X^j          (j = 0 .. nsym-1; erasures read as 0)
 *   locator     L(x) = prod over erased positions of (1 + X x)
 *   evaluator   W(x) = S(x) L(x) mod x^nsym
 *   value       e = X * W(X^-1) / L'(X^-1)                                        (fcr = 0; in GF(2^m), - is +)
 * and the erased symbol (read as 0) is e. ───────────────────────────────────────────────────────────────────────── */
int aesfh_rs_decode(unsigned k, unsigned nsym, unsigned width, aesfh_rs_row_fn row, void *ctx,
                    uint8_t *out, unsigned ostride)
{
    uint8_t S[AESFH_RS_MAXW][AESFH_RS_MAXSYM];   /* the syndromes, then (in place) the evaluator W, per column */
    uint8_t lam[AESFH_RS_MAXSYM + 1u];          /* the erasure locator, lam[d] = the coefficient of x^d */
    uint8_t pw[AESFH_RS_MAXSYM];
    unsigned n, pos, j, c, d, ne = 0u;
    if (!rs_params_ok(k, nsym, width) || !row || !out) return -1;
    n = k + nsym;

    /* the erasures, and the locator built from them — refused before anything is written */
    for (d = 0; d <= nsym; d++) lam[d] = 0u;
    lam[0] = 1u;
    for (pos = 0; pos < n; pos++) {
        uint8_t X;
        if (row(ctx, pos)) continue;
#ifndef FEC_FAULT_OVER_ERASE             /* R-C3: one erasure too many is ignored, not refused -> test_fec FAILS */
        if (ne == nsym) return -1;
#else
        if (ne == nsym) continue;
#endif
        X = aesfh_gf_pow2(n - 1u - pos);
        ne++;
        for (d = ne; d >= 1u; d--) lam[d] = (uint8_t)(lam[d] ^ aesfh_gf_mul(lam[d - 1u], X));
    }

    /* the syndromes, every column at once: one row read and nsym powers per held position */
    for (c = 0; c < width; c++)
        for (j = 0; j < nsym; j++) S[c][j] = 0u;
    if (ne) {
        for (pos = 0; pos < n; pos++) {
            const uint8_t *r = row(ctx, pos);
            uint8_t X, p = 1u;
            if (!r) continue;
            X = aesfh_gf_pow2(n - 1u - pos);
            for (j = 0; j < nsym; j++) { pw[j] = p; p = aesfh_gf_mul(p, X); }
            for (c = 0; c < width; c++) {
                const uint8_t v = r[c];
                if (v) for (j = 0; j < nsym; j++) S[c][j] = (uint8_t)(S[c][j] ^ aesfh_gf_mul(v, pw[j]));
            }
        }
        /* W = S * L mod x^nsym, in place: W[d] needs S[0..d], so d runs downward */
        for (c = 0; c < width; c++)
            for (d = nsym; d-- > 0u;) {
                uint8_t w = 0u;
                for (j = 0; j <= d && j <= ne; j++) w = (uint8_t)(w ^ aesfh_gf_mul(lam[j], S[c][d - j]));
                S[c][d] = w;
            }
    }

    /* the data rows: a held one copied, an erased one computed */
    for (pos = 0; pos < k; pos++) {
        const uint8_t *r = row(ctx, pos);
        uint8_t X, Xi, den = 0u, xp = 1u, scale;
        if (r) {
            for (c = 0; c < width; c++) out[pos * ostride + c] = r[c];
            continue;
        }
        X = aesfh_gf_pow2(n - 1u - pos);
        Xi = aesfh_gf_inv(X);
        /* L'(Xi): the odd-degree terms, lam[d] * Xi^(d-1) */
        for (d = 1; d <= ne; d += 2u) {
            den = (uint8_t)(den ^ aesfh_gf_mul(lam[d], xp));
            xp = aesfh_gf_mul(xp, aesfh_gf_mul(Xi, Xi));
        }
        scale = aesfh_gf_mul(X, aesfh_gf_inv(den));
        for (c = 0; c < width; c++) {
            uint8_t w = 0u, p = 1u;
            for (d = 0; d < nsym; d++) {
#ifndef FEC_FAULT_COLUMN                 /* R-C3: every column evaluated with column 0's W -> test_fec's width-8 checks FAIL */
                w = (uint8_t)(w ^ aesfh_gf_mul(S[c][d], p));
#else
                w = (uint8_t)(w ^ aesfh_gf_mul(S[0][d], p));
#endif
                p = aesfh_gf_mul(p, Xi);
            }
            out[pos * ostride + c] = aesfh_gf_mul(w, scale);
        }
    }
    return 0;
}

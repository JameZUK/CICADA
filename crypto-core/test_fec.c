/* test_fec — proves the Reed–Solomon erasure coder (fec.c) the data transport rebuilds lost blocks with (#146).
 *
 * What this proves:
 *   - the field: alpha = 2 has order 255 under 0x11d, and every nonzero element's inverse is its inverse;
 *   - encode and erasure decode match an INDEPENDENT implementation byte for byte: every vector in kat/rs_reedsolo.txt
 *     (the `reedsolo` library, tools/gen_fec_kat.py) — 18 shapes from 1+1 to 252+3 and the key blob's 198+32, each with
 *     a zero, an all-0xFF and a random message, decoded with exactly nsym erasures;
 *   - EVERY erasure pattern of two small codes (4+3: all 128; 8+3: all 2,048) is rebuilt when it has at most nsym
 *     erasures and refused, with the output untouched, when it has more;
 *   - rows of 8 bytes (the transport's shape): the columns are independent — random data, random erasures, the key
 *     blob's 198+32 at exactly 32 erasures rebuilt, at 33 refused;
 *   - FRESH PARITY (the retries): with 55 parity rows any 10 of the 65 positions rebuild a 10-row message, 9 do not;
 *   - bad parameters are refused and write nothing.
 * Fault injection (R-C3, the Makefile): FEC_FAULT_ROOT_OFFSET and FEC_FAULT_PARITY_ROW must FAIL the reedsolo KATs,
 * FEC_FAULT_OVER_ERASE the refusal checks, FEC_FAULT_COLUMN the 8-byte-row checks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "fec.h"

static int fails = 0;
static void ck(int c, const char *w)
{ if (c) printf("  ok    %s\n", w); else { printf("  FAIL  %s\n", w); fails++; } }

/* a row source: rows at base + pos*stride, present when have[pos] */
typedef struct { const uint8_t *base; unsigned stride; const uint8_t *have; } src_t;
static const uint8_t *src_row(void *ctx, unsigned pos)
{ const src_t *s = (const src_t *)ctx; return s->have[pos] ? s->base + pos * s->stride : 0; }

static uint32_t rng = 146u;
static unsigned rnd(void) { rng = rng * 1103515245u + 12345u; return (rng >> 16) & 0x7FFFu; }

static int hexin(const char *h, uint8_t *out, unsigned max)
{
    unsigned n = 0;
    while (h[0] && h[1] && n < max) { unsigned v; if (sscanf(h, "%2x", &v) != 1) return -1; out[n++] = (uint8_t)v; h += 2; }
    return (int)n;
}

static void t_field(void)
{
    unsigned i, a, bad = 0;
    for (i = 1; i < 255; i++) if (aesfh_gf_pow2(i) == 1u) bad++;
    ck(aesfh_gf_pow2(0) == 1u && aesfh_gf_pow2(255) == 1u && !bad, "alpha = 2 has order exactly 255 under 0x11d");
    for (a = 1, bad = 0; a < 256; a++) if (aesfh_gf_mul((uint8_t)a, aesfh_gf_inv((uint8_t)a)) != 1u) bad++;
    ck(!bad && aesfh_gf_inv(0) == 0u, "every nonzero element times its inverse is 1");
    ck(aesfh_gf_mul(0x80, 0x02) == 0x1Du && aesfh_gf_mul(0x53, 0x01) == 0x53, "the reduction polynomial is 0x11d");
}

static void t_kat(void)
{
    FILE *f = fopen("kat/rs_reedsolo.txt", "r");
    char line[2048], kind[8], a[1024], b[1024], c[1024];
    unsigned nenc = 0, ndec = 0, benc = 0, bdec = 0;
    if (!f) { ck(0, "kat/rs_reedsolo.txt opens"); return; }
    while (fgets(line, sizeof line, f)) {
        unsigned k, nsym;
        if (line[0] == '#') continue;
        if (sscanf(line, "%7s %u %u", kind, &k, &nsym) != 3) continue;
        if (!strcmp(kind, "enc")) {
            uint8_t msg[256], par[256], got[256];
            if (sscanf(line, "%*s %*u %*u %1023s %1023s", a, b) != 2 || hexin(a, msg, 256) != (int)k
                || hexin(b, par, 256) != (int)nsym) { bdec++; continue; }
            memset(got, 0xA5, sizeof got);
            if (aesfh_rs_encode(msg, k, 1, 1, got, nsym, 1) != 0 || memcmp(got, par, nsym)) {
                if (benc < 3) printf("        enc k=%u nsym=%u differs from reedsolo\n", k, nsym);
                benc++;
            }
            nenc++;
        } else if (!strcmp(kind, "dec")) {
            uint8_t rx[256], msg[256], have[256], out[256];
            char *p; unsigned i; src_t s;
            if (sscanf(line, "%*s %*u %*u %1023s %1023s %1023s", c, a, b) != 3 || hexin(a, rx, 256) != (int)(k + nsym)
                || hexin(b, msg, 256) != (int)k) { bdec++; continue; }
            memset(have, 1, sizeof have);
            for (p = strtok(c, ","); p; p = strtok(0, ",")) { i = (unsigned)atoi(p); if (i < 256) have[i] = 0; }
            s.base = rx; s.stride = 1; s.have = have;
            memset(out, 0x5A, sizeof out);
            if (aesfh_rs_decode(k, nsym, 1, src_row, &s, out, 1) != 0 || memcmp(out, msg, k)) {
                if (bdec < 3) printf("        dec k=%u nsym=%u did not rebuild reedsolo's message\n", k, nsym);
                bdec++;
            }
            ndec++;
        }
    }
    fclose(f);
    printf("        %u encode and %u decode vectors read\n", nenc, ndec);
    ck(nenc == 54 && ndec == 54, "all 108 reedsolo vectors are present (18 shapes x 3 messages x enc/dec)");
    ck(nenc && !benc, "KAT encode: every parity row equals reedsolo's");
    ck(ndec && !bdec, "KAT decode: every reedsolo erasure pattern rebuilds the message");
}

/* every erasure pattern of a k+nsym code with 1-byte rows */
static void t_exhaustive(unsigned k, unsigned nsym, const char *what)
{
    uint8_t cw[16], have[16], out[16];
    unsigned n = k + nsym, m, i, bad = 0, refused_ok = 0, refused_bad = 0, pats = 0;
    src_t s;
    for (i = 0; i < k; i++) cw[i] = (uint8_t)(0x11u * (i + 1u) ^ 0x5Cu);
    aesfh_rs_encode(cw, k, 1, 1, cw + k, nsym, 1);
    s.base = cw; s.stride = 1; s.have = have;
    for (m = 0; m < (1u << n); m++) {
        unsigned ne = 0;
        for (i = 0; i < n; i++) { have[i] = (uint8_t)!((m >> i) & 1u); ne += (m >> i) & 1u; }
        memset(out, 0xEE, sizeof out);
        if (ne <= nsym) {
            if (aesfh_rs_decode(k, nsym, 1, src_row, &s, out, 1) != 0 || memcmp(out, cw, k)) bad++;
        } else {
            int r = aesfh_rs_decode(k, nsym, 1, src_row, &s, out, 1);
            unsigned untouched = 1;
            for (i = 0; i < sizeof out; i++) if (out[i] != 0xEE) untouched = 0;
            if (r == -1 && untouched) refused_ok++; else refused_bad++;
        }
        pats++;
    }
    printf("        %s: %u patterns, %u refused\n", what, pats, refused_ok);
    {
        char w[160];
        snprintf(w, sizeof w, "%s: every pattern of <= %u erasures rebuilds the data", what, nsym); ck(!bad, w);
        snprintf(w, sizeof w, "%s: every pattern of > %u erasures is refused, output untouched", what, nsym);
        ck(!refused_bad && refused_ok, w);
    }
}

/* rows of 8 bytes: random data, `ne` random erasures; -> 1 rebuilt, 0 refused (out untouched), -1 wrong */
static int trial8(unsigned k, unsigned nsym, unsigned ne)
{
    static uint8_t cw[255 * 8], out[255 * 8];
    uint8_t have[255];
    unsigned n = k + nsym, i, e = 0;
    src_t s;
    for (i = 0; i < k * 8u; i++) cw[i] = (uint8_t)rnd();
    if (aesfh_rs_encode(cw, k, 8, 8, cw + k * 8u, nsym, 8) != 0) return -1;
    memset(have, 1, sizeof have);
    while (e < ne) { unsigned p = rnd() % n; if (have[p]) { have[p] = 0; e++; } }
    s.base = cw; s.stride = 8; s.have = have;
    memset(out, 0xEE, sizeof out);
    if (aesfh_rs_decode(k, nsym, 8, src_row, &s, out, 8) != 0) {
        for (i = 0; i < sizeof out; i++) if (out[i] != 0xEE) return -1;
        return 0;
    }
    return memcmp(out, cw, k * 8u) ? -1 : 1;
}

static void t_rows8(void)
{
    unsigned t, ok = 0, ref = 0, wrong = 0;
    for (t = 0; t < 40; t++) { int r = trial8(10, 3, rnd() % 4u); ok += r == 1; wrong += r != 1; }
    ck(!wrong && ok == 40, "8-byte rows, 10 + 3: 40 random patterns of 0-3 erasures all rebuilt");
    for (t = 0, ok = wrong = 0; t < 20; t++) { int r = trial8(198, 32, 32); ok += r == 1; wrong += r != 1; }
    ck(!wrong && ok == 20, "the key blob, 198 + 32 units of 8 bytes: 20 random patterns of exactly 32 erasures rebuilt");
    for (t = 0, ref = wrong = 0; t < 10; t++) { int r = trial8(198, 32, 33); ref += r == 0; wrong += r != 0; }
    ck(!wrong && ref == 10, "the key blob with 33 erasures: refused, output untouched (10 of 10)");
}

/* fresh parity on retries: a 10-row message with 55 parity rows; any 10 positions rebuild it, 9 do not */
static void t_fresh(void)
{
    unsigned t, ok = 0, wrong = 0, ref = 0;
    for (t = 0; t < 50; t++) { int r = trial8(10, 55, 55); ok += r == 1; wrong += r != 1; }
    ck(!wrong && ok == 50, "fresh parity: any 10 of 65 positions rebuild a 10-row message (50 random sets)");
    for (t = 0; t < 20; t++) { int r = trial8(10, 55, 56); ref += r == 0; wrong += r != 0; }
    ck(!wrong && ref == 20, "fresh parity: 9 of 65 positions are refused (20 of 20)");
}

/* a slice of the parity rows equals the same rows of the full encode, for every slice of a 10 + 55 code */
static void t_rows_slice(void)
{
    uint8_t d[10 * 8], full[55 * 8], part[55 * 8];
    unsigned i, first, count, bad = 0, slices = 0;
    for (i = 0; i < sizeof d; i++) d[i] = (uint8_t)rnd();
    aesfh_rs_encode(d, 10, 8, 8, full, 55, 8);
    for (first = 0; first < 55; first += 3)
        for (count = 1; first + count <= 55; count += 4) {
            memset(part, 0xEE, sizeof part);
            if (aesfh_rs_encode_rows(d, 10, 8, 8, 55, first, count, part, 8) != 0
                || memcmp(part, full + first * 8u, count * 8u) || part[count * 8u] != 0xEE) bad++;
            slices++;
        }
    printf("        %u slices of the 55 parity rows\n", slices);
    ck(!bad, "encode_rows: every slice equals those rows of the full encode, and writes nothing past it");
    memset(part, 0xEE, sizeof part);
    ck(aesfh_rs_encode_rows(d, 10, 8, 8, 55, 50, 6, part, 8) == -1 && aesfh_rs_encode_rows(d, 10, 8, 8, 55, 55, 1, part, 8) == -1
       && aesfh_rs_encode_rows(d, 10, 8, 8, 55, 0, 0, part, 8) == -1 && part[0] == 0xEE,
       "encode_rows refuses a slice past the last parity row or an empty one, and writes nothing");
}

static void t_bounds(void)
{
    uint8_t d[300], p[600], have[256];
    unsigned i, untouched = 1;
    src_t s;
    memset(d, 1, sizeof d); memset(p, 0xEE, sizeof p); memset(have, 1, sizeof have);
    s.base = d; s.stride = 1; s.have = have;
    ck(aesfh_rs_encode(d, 0, 1, 1, p, 3, 1) == -1 && aesfh_rs_encode(d, 4, 1, 1, p, 0, 1) == -1
       && aesfh_rs_encode(d, 200, 1, 1, p, 56, 1) == -1 && aesfh_rs_encode(d, 4, 1, 1, p, AESFH_RS_MAXSYM + 1u, 1) == -1
       && aesfh_rs_encode(d, 4, 9, 9, p, 3, 9) == -1 && aesfh_rs_encode(d, 4, 1, 0, p, 3, 1) == -1,
       "encode refuses k = 0, nsym = 0, k + nsym > 255, nsym > 64, width 0 or > 8");
    for (i = 0; i < sizeof p; i++) if (p[i] != 0xEE) untouched = 0;
    ck(untouched, "a refused encode writes nothing");
    ck(aesfh_rs_decode(0, 3, 1, src_row, &s, p, 1) == -1 && aesfh_rs_decode(200, 56, 1, src_row, &s, p, 1) == -1
       && aesfh_rs_decode(4, 3, 9, src_row, &s, p, 9) == -1 && aesfh_rs_decode(4, 3, 1, 0, &s, p, 1) == -1,
       "decode refuses the same bad parameters and a missing row source");
}

int main(void)
{
    printf("test_fec — Reed-Solomon erasure coding over GF(2^8) (#146)\n");
    t_field();
    t_kat();
    t_exhaustive(4, 3, "4 + 3");
    t_exhaustive(8, 3, "8 + 3");
    t_rows8();
    t_fresh();
    t_rows_slice();
    t_bounds();
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}

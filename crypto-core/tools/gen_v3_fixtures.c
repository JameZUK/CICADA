/* gen_v3_fixtures — builds the synthetic v3 receive fixtures that test_v3_pianchor, test_v3_reacq and test_v3_multicand
 * replay through the real receiver (v3_pianchor_fixture.h, _fixture2.h, _fixture3.h, v3_reacq_fixture.h,
 * v3_multicand_fixture.h).
 *
 * WHAT A FIXTURE IS. The 9-byte AMBE sub-frames a receiving radio's baseband delivered during one or two encrypted overs,
 * in delivery order, with everything the air did to them: sub-frames that never arrived, non-voice records at the head of
 * a call, junk between bursts, bit errors in the voice bits and in the MI nibble. Each fixture is rebuilt from:
 *   - a DAMAGE PROFILE, testdata/v3_<name>.damage: what a real off-air capture did to the transmitter's sub-frames;
 *   - the published synthetic seed, sender and known plaintext, V3_FIXTURE_SEED, V3_FIXTURE_SENDER and V3_FIXTURE_TXPAT
 *     (v3_fixture_seed.h);
 *   - crypto-core's own transmitter (aesfh_voice_tx_start_v3 / aesfh_voice_tx_subframe), so the ciphertext and the MI
 *     nibbles are produced by the code the radio runs.
 *
 * THE PROFILE FORMAT. Text, one item per line; a line starting with '#' is a comment.
 *   v3damage 1             format version
 *   name <name>            which fixture: selects the output header and its layout (FIXTURES below)
 *   records <n>            the number of records that follow
 *   seg <i> <iv0> <k>      over i: its first superframe IV (IV_0; the over's superframes carry IV_0, IV_0+1, ...), and the
 *                          capture record where it starts
 *   V <seg> <t> <e> <m>    the transmitter's sub-frame t of over <seg> (IV = IV_0 + t/18, sub-frame t%18), received with
 *                          XOR error <e> on bytes 0..4 (10 hex digits, byte 0 first) and <m> on the MI nibble (1 hex digit)
 *   X <n>                  a record that is not a placeable voice sub-frame (a non-voice head record, off-air junk, a frame
 *                          too damaged to place): it carried MI nibble <n>
 * Rebuilt as: V = the transmitter's sub-frame t of V3_FIXTURE_TXPAT, XOR <e> on bytes 0..4, MI nibble XOR <m>;
 * X = xorshift32 filler (seeded from the fixture name) with MI nibble <n>. A V record's bytes 5..7 and the high nibble of
 * byte 8 are left as the transmitter sent them: the receiving baseband rewrites bytes 5..7 in transit, and no test reads
 * them. Receive behaviour depends only on the MI nibbles (every lock, re-sync and re-acquire decision) and on whether
 * bytes 0..4 decrypt to the plaintext, and both are reproduced exactly: the fixtures built from the published seed give
 * the same counters, lock points and known-plaintext counts as the captures they came from.
 *
 * WHY THE PROFILES CARRY NOTHING SENSITIVE. They were extracted from captures between two bench radios with a private
 * extractor that held the bench seed; they contain:
 *   - IV_0 and MI nibbles: sent in the clear and computed from the IV alone (aesfh_iv_encode: Golay + CRC-4 of an over
 *     counter), i.e. what any receiver without the key already sees;
 *   - stream positions: the timing and order of delivery;
 *   - bit errors on bytes 0..4, only for records that matched the transmitter's sub-frame to within 4 of 40 bits (the
 *     runner-up position at least 4 bits further): the channel's residual errors, which do not depend on the key.
 * They contain no ciphertext and no keystream: a record that could not be placed with certainty keeps only its nibble, so
 * no "received XOR expected" of a misplaced record can expose keystream. They contain no voice: the captured overs carried
 * this fixed test pattern, and the profiles do not hold even that. Nothing in them is a function of the seed, so they
 * cannot be inverted to it; even keystream would only be AES-256 output under an HKDF-SHA256 key.
 *
 * Usage:
 *   gen_v3_fixtures <testdata-dir> <out-dir>          write the five headers into <out-dir>
 *   gen_v3_fixtures --check <testdata-dir> <dir>      rebuild in memory; exit 1 unless every header in <dir> is identical
 * `make -C crypto-core v3fixtures` rewrites the committed headers; `make v3fixturecheck` (run by `make test`) proves they
 * are what the profiles give, and its fault injection proves the check fails on a one-byte change (R-C3). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"
#include "mi.h"
#include "v3_fixture_seed.h"

#define MAX_REC  1024
#define MAX_SEG  4

typedef struct {
    const char *name, *file, *array, *prefix;   /* prefix: the macro prefix of style 0 */
    int style;     /* 0: <prefix>_IV0 / <prefix>_N + array[<prefix>_N][9]; 1: array[][9] + a sizeof count */
    const char *tail;                           /* style 1: what follows the array (%d = over 1's first record) */
    const char *about;                          /* the scenario, for the header comment */
} fixture_t;

static const fixture_t FIXTURES[] = {
    { "pianchor", "v3_pianchor_fixture.h", "pianchor_rec", "PIANCHOR", 0, NULL,
      " * The first 256 sub-frames delivered of one over whose PI carried IV_0 (PIANCHOR_IV0). The baseband did not deliver\n"
      " * the over's first voice burst and its first delivered frame (records 0..2) is not voice, so record 0 sits at\n"
      " * sub-frame 3 of superframe 0: an anchor that assumes record 0 = sub-frame 0 locks the right IV at the wrong phase.\n"
      " * The known-IV phase search must find phase 3.\n" },
    { "pianchor2", "v3_pianchor_fixture2.h", "pianchor2_rec", "PIANCHOR2", 0, NULL,
      " * One over from a request-paced transmitter: the call's first voice burst reaches the air, so three non-voice head\n"
      " * records come first and sub-frame 0 of superframe 0 is record 3 (phase 15 = -3) — a phase that a search over \"the\n"
      " * first fed sub-frame is sub-frame 0..17\" cannot contain. Apart from the head, nothing is damaged.\n" },
    { "pianchor3", "v3_pianchor_fixture3.h", "pianchor3_rec", "PIANCHOR3", 0, NULL,
      " * Fixture 2's head shape (three non-voice records, sub-frame 0 at record 3), but the third head nibble (0xa) EQUALS\n"
      " * exp[17], the last nibble of superframe 0, and IV_0 / IV_0+1 encode with the same first five nibbles. So after\n"
      " * 8 records the newest six match exp[17..22] exactly while the true alignment hangs off the start of the stream: a\n"
      " * unique full-window match at the WRONG phase, 17 sub-frames off. On the air, two voice records took bit errors in\n"
      " * their voice bits and one more a damaged MI nibble.\n" },
    { "reacq", "v3_reacq_fixture.h", "V3RE_OVER", NULL, 1,
      "#define V3RE_OVER_N   ((int)(sizeof(V3RE_OVER)/sizeof(V3RE_OVER[0])))\n"
      "#define V3RE_BOUNDARY %d   /* first sub-frame of over4 (the new over) */\n",
      " * Two consecutive overs fed as ONE receive session: over3 (IV stream 0x00030xxx, 256 records) then over4, a NEW\n"
      " * over (fresh IV stream 0x00034xxx, 256 records). A locked session free-wheeling over3's keystream finds over4's\n"
      " * boundary windows undecodable at its stale phase, so the boundary desync-detect never fires; the parallel\n"
      " * re-acquire (voice_session.c, AESFH_V3_NO_REACQ) finds over4's off-phase advance-consistent IV pair and re-locks.\n"
      " * Sub-frames lost on the air, bit errors and damaged nibbles throughout. V3RE_BOUNDARY = over4's first record.\n" },
    { "multicand", "v3_multicand_fixture.h", "V3MC_OVER", NULL, 1,
      "#define V3MC_OVER_N ((int)(sizeof(V3MC_OVER)/sizeof(V3MC_OVER[0])))\n",
      " * One over joined part-way through (IV stream 0x00024xxx), with off-air junk records between voice bursts. The real\n"
      " * IV 00024006 -> 7 -> 8 arrives clean every 18 sub-frames, but a false-positive MI window (one that passes the CRC by\n"
      " * chance, with Golay corrections) lands about one sub-frame after each, so a single candidate slot is overwritten\n"
      " * before the real pair can chain and a one-slot cold acquire never locks; the candidate ring does.\n" },
};
#define N_FIXTURES ((int)(sizeof FIXTURES / sizeof FIXTURES[0]))

typedef struct {
    char name[32];
    int n, nseg;
    uint32_t iv0[MAX_SEG];
    int start[MAX_SEG];
    char kind[MAX_REC];                 /* 'V' or 'X' */
    int seg[MAX_REC], t[MAX_REC];
    uint8_t e[MAX_REC][5], m[MAX_REC];
} profile_t;

static void die(const char *what, const char *where) __attribute__((noreturn));
static void die(const char *what, const char *where)
{
    fprintf(stderr, "gen_v3_fixtures: %s: %s\n", where, what);
    exit(2);
}

static void load_profile(const char *path, profile_t *p)
{
    FILE *f = fopen(path, "r");
    if (!f) die("cannot open", path);
    memset(p, 0, sizeof *p);
    char ln[256]; int want = -1, ver = 0;
    while (fgets(ln, sizeof ln, f)) {
        if (ln[0] == '#' || ln[0] == '\n') continue;
        char e[16]; unsigned u, v; int a, b;
        if (sscanf(ln, "v3damage %d", &ver) == 1) continue;
        if (sscanf(ln, "name %31s", p->name) == 1) continue;
        if (sscanf(ln, "records %d", &want) == 1) continue;
        if (sscanf(ln, "seg %d %x %d", &a, &u, &b) == 3) {
            if (a != p->nseg || a >= MAX_SEG || b < 0) die("bad seg line", path);
            p->iv0[a] = u; p->start[a] = b; p->nseg++; continue;
        }
        if (p->n >= MAX_REC) die("too many records", path);
        if (sscanf(ln, "V %d %d %15s %x", &a, &b, e, &v) == 4) {
            if (a < 0 || a >= p->nseg || b < 0 || b >= 4096 * AESFH_SUBFRAMES || strlen(e) != 10 || v > 15)
                die("bad V line", path);
            for (int j = 0; j < 5; j++) { unsigned x; if (sscanf(e + 2 * j, "%2x", &x) != 1) die("bad V error", path); p->e[p->n][j] = (uint8_t)x; }
            p->kind[p->n] = 'V'; p->seg[p->n] = a; p->t[p->n] = b; p->m[p->n] = (uint8_t)v; p->n++; continue;
        }
        if (sscanf(ln, "X %x", &v) == 1) {
            if (v > 15) die("bad X line", path);
            p->kind[p->n] = 'X'; p->m[p->n] = (uint8_t)v; p->n++; continue;
        }
        die("unrecognised line", path);
    }
    fclose(f);
    if (ver != 1 || !p->name[0] || !p->nseg || want != p->n) die("incomplete profile (version, name, seg or record count)", path);
}

/* the growing output text */
typedef struct { char *s; size_t n, cap; } buf_t;
static void put(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(buf_t *b, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int k = vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (k < 0) die("format", "output");
        if ((size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
        b->cap = b->cap * 2 + (size_t)k + 256;
        b->s = realloc(b->s, b->cap);
        if (!b->s) die("out of memory", "output");
    }
}

/* Build one fixture's records. Every V record is also checked by an independent path: decrypting it with a session
 * keyed directly from (seed, slot, its IV, the sender) must give V3_FIXTURE_TXPAT ^ e, and its nibble must be
 * aesfh_iv_encode's ^ m. */
static void build(const profile_t *p, uint8_t (*rec)[9])
{
    int maxt[MAX_SEG] = {0};
    for (int k = 0; k < p->n; k++) if (p->kind[k] == 'V' && p->t[k] + 1 > maxt[p->seg[k]]) maxt[p->seg[k]] = p->t[k] + 1;
    uint8_t (*clean[MAX_SEG])[9] = {0};
    for (int s = 0; s < p->nseg; s++) {
        clean[s] = calloc((size_t)maxt[s] + 1, 9);
        if (!clean[s]) die("out of memory", p->name);
        aesfh_voice_tx tx; aesfh_voice_tx_start_v3(&tx, V3_FIXTURE_SEED, V3_FIXTURE_SLOT, p->iv0[s], V3_FIXTURE_SENDER);
        for (int t = 0; t < maxt[s]; t++) { memcpy(clean[s][t], V3_FIXTURE_TXPAT, 9); aesfh_voice_tx_subframe(&tx, clean[s][t]); }
    }
    uint32_t x = 2166136261u;                                   /* filler: xorshift32 seeded by FNV-1a of the name */
    for (const char *c = p->name; *c; c++) x = (x ^ (uint8_t)*c) * 16777619u;
    if (!x) x = 1;
    for (int k = 0; k < p->n; k++) {
        if (p->kind[k] == 'X') {
            for (int j = 0; j < 9; j++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; rec[k][j] = (uint8_t)x; }
            rec[k][AESFH_MI_BYTE] = (uint8_t)((rec[k][AESFH_MI_BYTE] & ~AESFH_MI_MASK) | p->m[k]);
            continue;
        }
        const int s = p->seg[k], t = p->t[k];
        memcpy(rec[k], clean[s][t], 9);
        for (int j = 0; j < 5; j++) rec[k][j] ^= p->e[k][j];
        rec[k][AESFH_MI_BYTE] ^= p->m[k];
        /* the independent check */
        const uint32_t iv = p->iv0[s] + (uint32_t)(t / AESFH_SUBFRAMES);
        aesfh_session ses; uint8_t zero[9] = {0}, ks[9], nib[AESFH_MI_NIBBLES];
        if (aesfh_session_init_v2(&ses, V3_FIXTURE_SEED, V3_FIXTURE_SLOT, iv, V3_FIXTURE_SENDER) != 0) die("the fixture sender is refused", p->name);
        aesfh_frame_crypt(&ses, (uint32_t)(t % AESFH_SUBFRAMES), zero, ks, 9);
        aesfh_iv_encode(iv, nib);
        for (int j = 0; j < 5; j++)
            if ((uint8_t)(rec[k][j] ^ ks[j]) != (uint8_t)(V3_FIXTURE_TXPAT[j] ^ p->e[k][j])) die("V record does not decrypt to the plaintext", p->name);
        if ((rec[k][AESFH_MI_BYTE] & AESFH_MI_MASK) != ((nib[t % AESFH_SUBFRAMES] ^ p->m[k]) & AESFH_MI_MASK))
            die("V record carries the wrong MI nibble", p->name);
    }
    for (int s = 0; s < p->nseg; s++) free(clean[s]);
}

static const fixture_t *find(const char *name)
{
    for (int i = 0; i < N_FIXTURES; i++) if (!strcmp(FIXTURES[i].name, name)) return &FIXTURES[i];
    return NULL;
}

static void render(const fixture_t *fx, const profile_t *p, uint8_t (*rec)[9], buf_t *b)
{
    put(b, "/* %s — GENERATED by tools/gen_v3_fixtures.c from testdata/v3_%s.damage; do not edit.\n", fx->file, p->name);
    put(b, " * SYNTHETIC: a real capture's damage (lost sub-frames, non-voice records, bit errors, MI nibbles), rebuilt with the\n"
           " * published test seed V3_FIXTURE_SEED and known plaintext V3_FIXTURE_TXPAT (v3_fixture_seed.h) by crypto-core's own\n"
           " * transmitter. Records are 9-byte AMBE sub-frames in delivery order; byte 8's low nibble is the MI nibble.\n *\n");
    put(b, "%s */\n", fx->about);
    const char *ind = fx->style == 0 ? "    " : "  ";
    if (fx->style == 0) {
        put(b, "#define %s_IV0 0x%08xu\n#define %s_N %d\n", fx->prefix, p->iv0[0], fx->prefix, p->n);
        put(b, "static const unsigned char %s[%s_N][9] = {\n", fx->array, fx->prefix);
    } else {
        put(b, "static const unsigned char %s[][9] = {\n", fx->array);
    }
    for (int k = 0; k < p->n; k++) {
        put(b, "%s{", ind);
        for (int j = 0; j < 9; j++) put(b, "0x%02x%s", rec[k][j], j < 8 ? "," : "");
        put(b, "},\n");
    }
    put(b, "};\n");
    if (fx->style == 1) put(b, fx->tail, p->nseg > 1 ? p->start[1] : 0);
}

int main(int argc, char **argv)
{
    int check = argc == 4 && !strcmp(argv[1], "--check");
    if (argc != 3 && !check) {
        fprintf(stderr, "usage: gen_v3_fixtures <testdata-dir> <out-dir> | --check <testdata-dir> <dir>\n");
        return 2;
    }
    const char *tdir = argv[check ? 2 : 1], *odir = argv[check ? 3 : 2];
    static profile_t p; static uint8_t rec[MAX_REC][9];
    int bad = 0;
    for (int i = 0; i < N_FIXTURES; i++) {
        const fixture_t *fx = &FIXTURES[i];
        char path[1024];
        snprintf(path, sizeof path, "%s/v3_%s.damage", tdir, fx->name);
        load_profile(path, &p);
        if (find(p.name) != fx) die("profile name does not match its file", path);
        if ((fx->style == 1 && fx->tail && strstr(fx->tail, "%d") && p.nseg < 2) || (fx->style == 0 && p.nseg != 1))
            die("segment count does not fit the fixture's layout", path);
        build(&p, rec);
        buf_t b = {0};
        b.cap = 4096; b.s = malloc(b.cap);
        if (!b.s) die("out of memory", path);
        render(fx, &p, rec, &b);
        snprintf(path, sizeof path, "%s/%s", odir, fx->file);
        if (check) {
            int same = 0;
            FILE *f = fopen(path, "rb");
            char *old = malloc(b.n + 1);
            if (!old) die("out of memory", path);
            if (f) { size_t got = fread(old, 1, b.n + 1, f); same = got == b.n && !memcmp(old, b.s, b.n); fclose(f); }
            printf("  %-26s %s\n", fx->file, same ? "identical to its profile" : "*** DIFFERS from what its profile gives");
            bad += !same;
            free(old);
        } else {
            FILE *f = fopen(path, "wb");
            if (!f || fwrite(b.s, 1, b.n, f) != b.n || fclose(f)) die("cannot write", path);
            printf("  wrote %s (%d records)\n", path, p.n);
        }
        free(b.s);
    }
    if (check) printf("gen_v3_fixtures --check: %s\n", bad ? "FAIL" : "PASS — every fixture header is what its damage profile gives");
    return bad ? 1 : 0;
}

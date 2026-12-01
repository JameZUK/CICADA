/* AMBE+2 channel-coding tests.
 *
 * The KAT vectors are REAL: each pair is one frame of a stock D878's own
 * encrypted transmission, captured off the air — the info bits as a receiver
 * decoded them, and the 72 bits that were actually on the air. The full set of
 * 288 frames is the corpus `make corpus` feeds in, and all 288 pass.
 *
 * A synthetic vector would only prove the encoder agrees with itself. These
 * prove it agrees with a stock radio.
 */
#include <stdio.h>
#include <string.h>
#include "ambe_fec.h"

static const struct { uint8_t info[7]; uint8_t coded[9]; } KAT[] = {
    { {0x6a,0x95,0x92,0x7f,0xec,0x81,0x80}, {0x7b,0xf1,0xa5,0x96,0xe3,0x68,0xa2,0x2a,0x3b} },
    { {0xce,0x69,0xa2,0x31,0x0b,0xd3,0x00}, {0xf8,0x60,0xad,0xa1,0x3f,0x90,0x52,0x2d,0x58} },
    { {0xab,0xd1,0x1d,0x40,0x70,0x63,0x80}, {0x86,0xb5,0xd6,0xaa,0xec,0x5d,0xa0,0x85,0x99} },
    { {0x12,0x27,0x35,0xb1,0x6d,0xf5,0x80}, {0x30,0x3f,0x65,0xb0,0x11,0x97,0xd2,0x70,0x5d} },
    { {0xef,0xc2,0x2b,0x11,0x85,0x23,0x00}, {0xbf,0xc6,0xca,0x9c,0x9a,0x65,0xc4,0x69,0x94} },
    { {0x58,0xb1,0xea,0xb5,0x8c,0xc5,0x80}, {0x19,0x2c,0xe3,0x12,0xc7,0xfa,0x8e,0xf4,0x3d} },
    { {0x93,0x7d,0x3a,0x24,0xf3,0x68,0x80}, {0xc3,0x79,0x34,0x8b,0x1e,0x9d,0x4f,0x48,0x61} },
    { {0xb5,0x68,0x90,0x22,0x84,0xbc,0x00}, {0xc5,0xec,0x68,0x38,0x4f,0xa5,0xd3,0x58,0x8a} },
    { {0xda,0xdf,0xe4,0x41,0x0d,0x53,0x00}, {0x9e,0x2c,0xc7,0xf6,0xfc,0x38,0x7c,0xc9,0x5c} },
    { {0xf9,0xbb,0x4c,0x7d,0x27,0xca,0x80}, {0xfe,0xcf,0x82,0x1f,0xd1,0x98,0xef,0xa7,0x65} },
    { {0xfa,0x47,0x82,0x18,0xc7,0x74,0x80}, {0xaf,0x98,0xe2,0xb1,0x18,0x71,0x9c,0x7a,0x45} },
    { {0xc0,0x85,0x09,0x11,0x7d,0x47,0x80}, {0x9a,0x53,0x13,0x30,0xd0,0x74,0x08,0xfd,0xd5} },
};
#define NKAT ((int)(sizeof KAT / sizeof KAT[0]))

static int fails;

static void hex(const char *tag, const uint8_t *b, int n)
{
    printf("    %s ", tag);
    for (int i = 0; i < n; i++) printf("%02x", b[i]);
    printf("\n");
}

static void kat(void)
{
    int ok = 0;
    for (int i = 0; i < NKAT; i++) {
        uint8_t c[9];
        ambe_fec_encode(KAT[i].info, c);
        if (memcmp(c, KAT[i].coded, 9) == 0) { ok++; continue; }
        fails++;
        printf("  KAT %d MISMATCH\n", i);
        hex("want", KAT[i].coded, 9);
        hex("got ", c, 9);
    }
    printf("  encode vs stock's own air frames: %d/%d\n", ok, NKAT);

    ok = 0;
    for (int i = 0; i < NKAT; i++) {
        uint8_t v[7];
        int e = ambe_fec_decode(KAT[i].coded, v);
        if (e == 0 && memcmp(v, KAT[i].info, 7) == 0) { ok++; continue; }
        fails++;
        printf("  DECODE %d MISMATCH (errs=%d)\n", i, e);
        hex("want", KAT[i].info, 7);
        hex("got ", v, 7);
    }
    printf("  decode of the same frames:        %d/%d (0 corrections each)\n", ok, NKAT);
}

/* Deterministic PRNG so a failure is reproducible. */
static uint32_t rs = 0x12345678u;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static void roundtrip(void)
{
    int ok = 0, n = 20000;
    for (int i = 0; i < n; i++) {
        uint8_t in[7] = {0}, c[9], out[7];
        for (int k = 0; k < 6; k++) in[k] = (uint8_t)rnd();
        in[6] = (uint8_t)(rnd() & 0x80);          /* only bit 48 is used */
        ambe_fec_encode(in, c);
        if (ambe_fec_decode(c, out) == 0 && memcmp(in, out, 7) == 0) ok++;
    }
    printf("  random round-trip:                %d/%d\n", ok, n);
    if (ok != n) fails++;
}

static void correction(void)
{
    /* Up to 3 errors inside either Golay word must be corrected. Errors in the
     * 25 uncoded bits are NOT protected — that is the code, not a defect, and
     * it is why the keystream must not rely on them being clean. */
    int prot_ok = 0, prot_n = 0;
    for (int i = 0; i < 3000; i++) {
        uint8_t in[7] = {0}, c[9], out[7];
        for (int k = 0; k < 6; k++) in[k] = (uint8_t)rnd();
        in[6] = (uint8_t)(rnd() & 0x80);
        ambe_fec_encode(in, c);

        /* flip 1..3 bits, all inside row 0's coded positions */
        static const int r0[24] = {0,4,8,12,16,20,24,28,32,36,40,44,
                                   48,52,56,60,64,68,1,5,9,13,17,21};
        int nerr = 1 + (int)(rnd() % 3), used = 0, pick[3];
        for (int e = 0; e < nerr; e++) {
            int p, dup;
            do {
                p = r0[rnd() % 24];
                dup = 0;
                for (int q = 0; q < used; q++) if (pick[q] == p) dup = 1;
            } while (dup);
            pick[used++] = p;
            c[p >> 3] ^= (uint8_t)(0x80u >> (p & 7));
        }
        prot_n++;
        if (ambe_fec_decode(c, out) >= 0 && memcmp(in, out, 7) == 0) prot_ok++;
    }
    printf("  <=3 errors in the Golay-24 word:  %d/%d corrected\n", prot_ok, prot_n);
    if (prot_ok != prot_n) fails++;
}

/* Optional: verify against the WHOLE captured corpus rather than the 12 embedded
 * vectors — `make corpus` feeds it the 288 stock frames. Keeps the unit test
 * dependency-free while making the 288/288 claim reproducible from the repo. */
static int nib(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int readhex(FILE *f, uint8_t *b, int n)
{
    for (int i = 0; i < n; i++) {
        int hi, lo;
        do { hi = fgetc(f); } while (hi != EOF && nib(hi) < 0);
        if (hi == EOF) return 0;
        lo = fgetc(f);
        if (lo == EOF || nib(lo) < 0) return 0;
        b[i] = (uint8_t)((nib(hi) << 4) | nib(lo));
    }
    int c;                                   /* skip the rest of the line */
    while ((c = fgetc(f)) != EOF && c != '\n') { }
    return 1;
}

static int corpus(const char *infop, const char *codedp)
{
    FILE *fi = fopen(infop, "r"), *fc = fopen(codedp, "r");
    if (!fi || !fc) { printf("  corpus: cannot open\n"); return 1; }
    uint8_t in[7], burst[27], got[9];
    int n = 0, ok = 0;
    while (readhex(fc, burst, 27)) {
        for (int s = 0; s < 3; s++) {
            if (!readhex(fi, in, 7)) goto done;
            ambe_fec_encode(in, got);
            n++;
            if (memcmp(got, burst + s * 9, 9) == 0) ok++;
        }
    }
done:
    fclose(fi); fclose(fc);
    printf("  corpus: %d/%d stock frames reproduced exactly\n", ok, n);
    return (n && ok == n) ? 0 : 1;
}

int main(int argc, char **argv)
{
    printf("AMBE+2 2450+1150 channel coding\n");
    kat();
    roundtrip();
    correction();
    if (argc == 3) fails += corpus(argv[1], argv[2]);
    printf(fails ? "FAIL\n" : "PASS\n");
    return fails ? 1 : 0;
}

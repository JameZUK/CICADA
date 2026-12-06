/* mlkem_qemu.c — runs CICADA's ML-KEM-1024 (crypto-core/mlkem1024.c over the vendored pqm4 code), compiled with the
 * firmware's own Cortex-M4 flags, under user-mode qemu-arm: the objects that link into the image, executed on the host.
 * No libc: raw Linux syscalls (read/write/open/close/exit) and a naked _start that hands argc/argv to c_main.
 *
 *   kat <file>              the NIST ACVP vectors (crypto-core/kat/mlkem1024_acvp.txt, tools/gen_mlkem_kat.py): every
 *                           line must pass; prints "  ok    <kind> <tcId>" or "  FAIL  <kind>: tcId <n> <what>" and
 *                           exits with the failure count. The `<kind>:` tags let each mutant be caught in its own check.
 *   keygen <d hex> <z hex>  prints "ek <hex>" and "dk <hex>"            } the OpenSSL cross-check (tools/mlkem_xcheck.py)
 *   encaps <ek file> <m hex> prints "ct <hex>" and "ss <hex>", or "refused"  } drives these; files hold hex
 *   decaps <dk file> <ct file> prints "ss <hex>", or "refused"          }
 *
 * Built and run by the firmware gate `mlkemkat` (firmware/monitor/Makefile). */
#include <stddef.h>
#include <stdint.h>
#include "mlkem1024.h"
#include "sha256.h"

/* the firmware supplies these (main.c); the harness has no libc */
void *memcpy(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; return d; }
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *a = d; const uint8_t *b = s;
    if (a < b) while (n--) *a++ = *b++; else { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}
void *memset(void *d, int c, size_t n) { uint8_t *a = d; while (n--) *a++ = (uint8_t)c; return d; }
int memcmp(const void *x, const void *y, size_t n) {
    const uint8_t *a = x, *b = y; for (; n; n--, a++, b++) if (*a != *b) return *a - *b; return 0;
}

static long sys3(long n, long a, long b, long c) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory");
    return r0;
}
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void out(const char *s) { sys3(4, 1, (long)s, (long)slen(s)); }
static void outn(long v) {
    char b[24]; int i = 23; b[i] = 0; int neg = v < 0; unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--i] = '-';
    out(b + i);
}
static void outhex(const char *tag, const uint8_t *p, size_t n) {
    static const char H[] = "0123456789abcdef"; char c[2];
    out(tag); out(" ");
    for (size_t i = 0; i < n; i++) { c[0] = H[p[i] >> 4]; c[1] = H[p[i] & 15]; sys3(4, 1, (long)c, 2); }
    out("\n");
}
__attribute__((noreturn, noinline, used)) void quit(int code) { sys3(1, code, 0, 0); for (;;) {} }   /* _start calls it */

static char g_file[110000];
static long slurp(const char *path) {
    long fd = sys3(5, (long)path, 0, 0);
    if (fd < 0) return -1;
    long n = 0, r;
    while (n < (long)sizeof g_file - 1 && (r = sys3(3, fd, (long)(g_file + n), (long)(sizeof g_file - 1 - n))) > 0) n += r;
    sys3(6, fd, 0, 0);
    g_file[n] = 0;
    return n;
}
static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
/* parse exactly n bytes of hex at *s (then skip one separator); -1 on a wrong length or a bad digit */
static int hexn(const char **s, uint8_t *dst, size_t n) {
    const char *p = *s;
    for (size_t i = 0; i < n; i++) {
        int a = hexval(p[0]), b = hexval(p[1]);
        if (a < 0 || b < 0) return -1;
        dst[i] = (uint8_t)(a << 4 | b); p += 2;
    }
    if (*p != ' ' && *p != '\n' && *p != '\r' && *p != 0) return -1;
    while (*p == ' ') p++;
    *s = p;
    return 0;
}
static long num(const char **s) {
    long v = 0; const char *p = *s;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    while (*p == ' ') p++;
    *s = p; return v;
}
static int word(const char **s, const char *w) {
    size_t n = slen(w); const char *p = *s;
    for (size_t i = 0; i < n; i++) if (p[i] != w[i]) return 0;
    if (p[n] != ' ') return 0;
    *s = p + n + 1; return 1;
}

static uint8_t ek[AESFH_MLKEM_EK], dk[AESFH_MLKEM_DK], ct[AESFH_MLKEM_CT], ss[32], want[32], h[32], d32[32], z32[32];
static int fails, passes;
static void verdict(int ok, const char *kind, long tc, const char *what) {
    if (ok) { passes++; out("  ok    "); out(kind); out(" "); outn(tc); out("\n"); return; }
    fails++; out("  FAIL  "); out(kind); out(": tcId "); outn(tc); out(" "); out(what); out("\n");
}

/* #129: the exported H is SHA3-256 (FIPS 202 "abc" vector), and dk + AESFH_MLKEM_DK_EK_OFF is ek || H(ek) — the hybrid
 * pairing airs that span as its blob, so the layout is checked on the image's own objects */
static int h_checks(void) {
    static const uint8_t ABC_SHA3[32] = { 0x3a,0x98,0x5d,0xa7,0x4f,0xe2,0x25,0xb2,0x04,0x5c,0x17,0x2d,0x6b,0xd3,0x90,0xbd,
                                          0x85,0x5f,0x08,0x6e,0x3e,0x9d,0x52,0x5b,0x46,0xbf,0xe2,0x45,0x11,0x43,0x15,0x32 };
    uint8_t h[32], dd[32], zz[32]; int bad = 0;
    aesfh_mlkem_h(h, (const uint8_t *)"abc", 3);
    if (memcmp(h, ABC_SHA3, 32)) { out("  FAIL  H(\"abc\") is not SHA3-256\n"); bad++; }
    for (int i = 0; i < 32; i++) { dd[i] = (uint8_t)i; zz[i] = (uint8_t)(0x80 + i); }
    aesfh_mlkem_keygen(ek, dk, dd, zz);
    aesfh_mlkem_h(h, ek, sizeof ek);
    if (memcmp(dk + AESFH_MLKEM_DK_EK_OFF, ek, sizeof ek) || memcmp(dk + AESFH_MLKEM_DK_HEK_OFF, h, 32)) {
        out("  FAIL  dk + 1536 is not ek || H(ek)\n"); bad++; }
    /* the pairing keygens with ek = dk + 1536 (no separate 1,568-byte buffer): the same dk, byte for byte */
    { static uint8_t dk2[AESFH_MLKEM_DK];
      aesfh_mlkem_keygen(dk2 + AESFH_MLKEM_DK_EK_OFF, dk2, dd, zz);
      if (memcmp(dk2, dk, sizeof dk2)) { out("  FAIL  keygen with ek aliased into dk gives another dk\n"); bad++; } }
    if (!bad) out("  ok    H = SHA3-256; dk + 1536 = ek || H(ek); keygen with ek aliased into dk is identical\n");
    return bad;
}

static int run_kat(const char *path) {
    if (slurp(path) < 0) { out("mlkemkat: cannot read "); out(path); out("\n"); return 1; }
    if (h_checks()) { out("mlkemkat: the H / dk-layout checks FAILED\n"); return 1; }
    const char *p = g_file; int lines = 0;
    while (*p) {
        const char *eol = p; while (*eol && *eol != '\n') eol++;
        if (*p != '#' && p != eol) {
            const char *s = p; long tc; int bad = 0; lines++;
            if (word(&s, "keygen")) {
                uint8_t hek[32], hdk[32]; tc = num(&s);
                bad = hexn(&s, d32, 32) | hexn(&s, z32, 32) | hexn(&s, hek, 32) | hexn(&s, hdk, 32);
                if (!bad) {
                    aesfh_mlkem_keygen(ek, dk, d32, z32);
                    uint8_t a[32], b[32]; sha256(ek, sizeof ek, a); sha256(dk, sizeof dk, b);
                    verdict(!memcmp(a, hek, 32) && !memcmp(b, hdk, 32), "keygen", tc, "ek/dk differ from ACVP");
                }
            } else if (word(&s, "encaps")) {
                uint8_t m[32], hc[32]; tc = num(&s);
                bad = hexn(&s, ek, sizeof ek) | hexn(&s, m, 32) | hexn(&s, hc, 32) | hexn(&s, want, 32);
                if (!bad) {
                    int r = aesfh_mlkem_encaps(ct, ss, ek, m); sha256(ct, sizeof ct, h);
                    verdict(r == 0 && !memcmp(h, hc, 32) && !memcmp(ss, want, 32), "encaps", tc, "c or k differ from ACVP");
                }
            } else if (word(&s, "decaps")) {
                tc = num(&s); long valid = num(&s);
                bad = hexn(&s, dk, sizeof dk) | hexn(&s, ct, sizeof ct) | hexn(&s, want, 32);
                if (!bad) {
                    int r = aesfh_mlkem_decaps(ss, ct, dk);
                    verdict(r == 0 && !memcmp(ss, want, 32), valid ? "decaps-valid" : "decaps-reject", tc,
                            valid ? "k differs from ACVP" : "the implicit-rejection key differs from ACVP");
                }
            } else if (word(&s, "ekcheck")) {
                tc = num(&s); long pass = num(&s);
                bad = hexn(&s, ek, sizeof ek);
                if (!bad) {
                    /* through the real entry point: a refused ek must not be encapsulated to */
                    uint8_t m[32] = {0}; int r = aesfh_mlkem_encaps(ct, ss, ek, m);
                    verdict((r == 0) == (pass != 0) && aesfh_mlkem_ek_check(ek) == (pass != 0), "ekcheck", tc,
                            pass ? "a valid ek was refused" : "an ek with a coefficient >= q was accepted");
                }
            } else if (word(&s, "dkcheck")) {
                tc = num(&s); long pass = num(&s);
                bad = hexn(&s, dk, sizeof dk);
                if (!bad) {
                    memset(ct, 0, sizeof ct); int r = aesfh_mlkem_decaps(ss, ct, dk);
                    verdict((r == 0) == (pass != 0) && aesfh_mlkem_dk_check(dk) == (pass != 0), "dkcheck", tc,
                            pass ? "a valid dk was refused" : "a dk with a modified H(ek) was accepted");
                }
            } else bad = 1;
            if (bad) { fails++; out("  FAIL  parse: line "); outn(lines); out("\n"); }
        }
        p = *eol ? eol + 1 : eol;
    }
    if (lines < 21) { out("mlkemkat: BROKEN — "); outn(lines); out(" vector lines, expected 21\n"); return 1; }
    out("mlkemkat: "); outn(passes); out(" ACVP ML-KEM-1024 vectors passed, "); outn(fails); out(" failed\n");
    return fails;
}

static int load_hexfile(const char *path, uint8_t *dst, size_t n) {
    if (slurp(path) < 0) return -1;
    const char *p = g_file; return hexn(&p, dst, n);
}

int c_main(int argc, char **argv) {
    if (argc >= 3 && !memcmp(argv[1], "kat", 4)) return run_kat(argv[2]);
    if (argc >= 4 && !memcmp(argv[1], "keygen", 7)) {
        const char *a = argv[2], *b = argv[3];
        if (hexn(&a, d32, 32) || hexn(&b, z32, 32)) { out("bad args\n"); return 2; }
        aesfh_mlkem_keygen(ek, dk, d32, z32); outhex("ek", ek, sizeof ek); outhex("dk", dk, sizeof dk); return 0;
    }
    if (argc >= 4 && !memcmp(argv[1], "encaps", 7)) {
        uint8_t m[32]; const char *a = argv[3];
        if (load_hexfile(argv[2], ek, sizeof ek) || hexn(&a, m, 32)) { out("bad args\n"); return 2; }
        if (aesfh_mlkem_encaps(ct, ss, ek, m)) { out("refused\n"); return 0; }
        outhex("ct", ct, sizeof ct); outhex("ss", ss, 32); return 0;
    }
    if (argc >= 4 && !memcmp(argv[1], "decaps", 7)) {
        if (load_hexfile(argv[2], dk, sizeof dk)) { out("bad dk\n"); return 2; }
        if (load_hexfile(argv[3], ct, sizeof ct)) { out("bad ct\n"); return 2; }
        if (aesfh_mlkem_decaps(ss, ct, dk)) { out("refused\n"); return 0; }
        outhex("ss", ss, 32); return 0;
    }
    out("usage: kat <file> | keygen <d> <z> | encaps <ekfile> <m> | decaps <dkfile> <ctfile>\n");
    return 2;
}

/* Linux hands a static process sp -> [argc][argv...][0][envp...]; Thumb entry, no libc */
__attribute__((naked, noreturn)) void _start(void) {
    __asm__ volatile(
        "ldr r0, [sp]      \n"
        "add r1, sp, #4    \n"
        "bl  c_main        \n"
        "bl  quit          \n");
}

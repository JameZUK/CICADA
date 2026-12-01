/* monparse_test.c — host self-check of the monitor's number parsing and the TX key-down clamp.
 * Exercises the shipped monparse.h (io.inc.c is a thin alias over it), not a copy. `make parse`.
 * Every case below guards a parse that once went wrong, or a safety limit. See the notes in monparse.h. */
#include <stdio.h>
#include <string.h>
#include "monparse.h"

static int fails = 0, checks = 0;

static void eq_num(const char *in, int exp_ok, uint32_t exp_v, const char *why)
{
    int ok = 1; uint32_t v = mp_parse_num(in, &ok);
    checks++;
    int bad = (ok != exp_ok) || (exp_ok && v != exp_v);
    if (bad) { fails++;
        printf("  FAIL parse_num(\"%s\") -> ok=%d v=%u   expected ok=%d v=%u   [%s]\n",
               in, ok, v, exp_ok, exp_v, why);
    } else {
        printf("  ok   parse_num(\"%-10s\") = %-10u %s\n", in, exp_ok ? v : 0u, why);
    }
}

static void eq_dec(const char *in, uint32_t def, uint32_t exp, const char *why)
{
    uint32_t v = mp_parse_dec(in, def);
    checks++;
    if (v != exp) { fails++;
        printf("  FAIL parse_dec(\"%s\", def=%u) -> %u   expected %u   [%s]\n", in, def, v, exp, why);
    } else {
        printf("  ok   parse_dec(\"%-10s\", def=%-5u) = %-10u %s\n", in, def, v, why);
    }
}

static void eq_clamp(uint32_t in, uint32_t exp, const char *why)
{
    uint32_t v = mp_clamp_keydown(in);
    checks++;
    if (v != exp) { fails++; printf("  FAIL clamp_keydown(%u) -> %u   expected %u   [%s]\n", in, v, exp, why); }
    else          { printf("  ok   clamp_keydown(%-6u) = %-4u %s\n", in, v, why); }
}

int main(void)
{
    printf("monitor parse/clamp self-check (shared monparse.h — the code io.inc.c actually calls)\n");

    printf("\nparse_num — HEX BY DEFAULT. This is the documented CLI contract for ~50 args.\n");
    eq_num("12",       1, 0x12,     "bare digits are HEX: \"12\" is 18, not 12");
    eq_num("436325",   1, 0x436325, "★ the `ptt freq 436325` incident: 4,416,293 kHz, not 436 MHz");
    eq_num("0x40",     1, 0x40,     "explicit 0x");
    eq_num("d12",      1, 12,       "leading d = decimal");
    eq_num("ff",       1, 0xff,     "lowercase hex");
    eq_num("FF",       1, 0xff,     "uppercase hex");
    eq_num("d",        0, 0,        "a bare `d` has no digits -> ok=0 (must not read as 0 silently)");
    eq_num("",         0, 0,        "empty -> ok=0");
    eq_num("12g",      0, 0,        "trailing junk is a parse FAILURE, not a partial parse");
    eq_num("dff",      0, 0,        "hex digits after `d` are invalid in decimal mode");
    eq_num("ffffffff", 1, 0xffffffffu, "8 hex digits fill 32 bits exactly");
    eq_num("1000000ff",0, 0,        "★ #337 U9-2 a 9th hex digit OVERFLOWS -> ok=0 (it kept the last 8: `rf apccap 1000000ff` = no cap)");
    eq_num("0x100000001",0, 0,      "★ #337 U9-2 0x-prefixed overflow refused (`dmrid 0x100000001` wrote ID 1)");
    eq_num("d4294967295",1, 0xffffffffu, "decimal max fits");
    eq_num("d4294967296",0, 0,      "★ #337 U9-2 decimal overflow refused (wrapped to 0)");

    printf("\nparse_dec — DECIMAL-FIRST. All three notations must agree on 123.\n");
    eq_dec("123",  99, 123, "bare digits are DECIMAL here (opposite of parse_num — deliberate)");
    eq_dec("d123", 99, 123, "★ the `rf rxwatch d60` incident: `d` must NOT fall through to the default");
    eq_dec("0x7b", 99, 123, "explicit hex is honoured (previously parsed as 0 — worse than the default)");
    eq_dec("0X7B", 99, 123, "capital 0X");
    eq_dec("",     20, 20,  "no digits -> default (this is how rxwatch silently used 20 s)");
    eq_dec("abc",  20, 20,  "non-numeric -> default");
    eq_dec("d",    20, 20,  "bare `d` is not a decimal prefix (gated on a following DIGIT)");
    eq_dec("dx",   20, 20,  "`d` must not swallow a real token");
    eq_dec("0x",   20, 20,  "`0x` with no digits -> default");
    eq_dec("60",   20, 60,  "the value the voided run actually wanted");
    eq_dec("30s",  20, 20,  "★ #337 U3-9 trailing junk refuses the whole token (was 30)");
    eq_dec("1e3",  20, 20,  "★ #337 U3-9 `1e3` is not 1");
    eq_dec("4294967295", 20, 4294967295u, "the largest 32-bit value is accepted");
    eq_dec("4294967296", 20, 20, "★ #337 U3-9 past 32 bits refuses (was a silent wrap to 0)");
    /* the refused marker and the number-token test the keyed loops use */
    eq_dec("439.000", MP_DEC_BAD, MP_DEC_BAD, "★ #337 U4-3 a dotted kHz is REFUSED (MP_DEC_BAD), never 0 -> the current channel");
    eq_dec("30", MP_DEC_BAD, 30, "a good decimal under the refused marker");
    if (!mp_is_numtok("10") || !mp_is_numtok("d10") || mp_is_numtok("plain") || mp_is_numtok("data") || mp_is_numtok("d"))
        { printf("FAIL mp_is_numtok\n"); fails++; } else printf("  ok   mp_is_numtok: numbers yes, words no\n");
    eq_dec("0x7bz", 20, 20, "★ #337 U3-9 trailing junk after hex refuses");
    eq_dec("0x100000000", 20, 20, "★ #337 U3-9 a ninth hex digit refuses");
    eq_dec("0xFFFFFFFF", 20, 0xFFFFFFFFu, "eight hex digits are accepted");

    printf("\nparse_num vs parse_dec — the disagreement is INTENTIONAL. Pinned so it stays deliberate.\n");
    {
        /* a shared flag: a failed first argument stays failed after a good second one */
        { int o = 1; (void)mp_parse_num("1g000", &o); (void)mp_parse_num("10", &o);
          if(o){ printf("FAIL ★ U16-1 a good 2nd parse cleared the 1st's failure (sct wflash 1g000 10 wrote at 0)\n"); fails++; } }
        int ok = 1; uint32_t a = mp_parse_num("60", &ok); uint32_t b = mp_parse_dec("60", 0);
        checks++;
        if (a == 0x60 && b == 60) printf("  ok   \"60\": parse_num=%u (0x60)  parse_dec=%u  — differ ON PURPOSE\n", a, b);
        else { fails++; printf("  FAIL \"60\": parse_num=%u parse_dec=%u — expected 96 and 60\n", a, b); }

        ok = 1; a = mp_parse_num("d60", &ok); b = mp_parse_dec("d60", 0);
        checks++;
        if (a == 60 && b == 60) printf("  ok   \"d60\": both parsers agree on %u — `d` is the UNIVERSAL safe notation\n", a);
        else { fails++; printf("  FAIL \"d60\": parse_num=%u parse_dec=%u — expected 60 and 60\n", a, b); }
    }

    printf("\nclamp_keydown — ★ TX SAFETY. This bounds PA-on time; a silent change here is thermal.\n");
    eq_clamp(0,     1,  "0 -> 1 (never a zero-length key)");
    eq_clamp(1,     1,  "lower bound");
    eq_clamp(8,     8,  "the routine bench value passes through");
    eq_clamp(10,    10, "the 2026-07-04 norm passes through");
    /* Relative to the constant, never a literal: a test that restates a number it does not own goes stale the moment the
     * number moves. */
    eq_clamp(MP_PA_INTERLOCK_S / 2u,   MP_PA_INTERLOCK_S / 2u, "below the ceiling passes through");
    eq_clamp(MP_PA_INTERLOCK_S,        MP_PA_INTERLOCK_S, "the one hard limit itself");
    eq_clamp(MP_PA_INTERLOCK_S + 1u,   MP_PA_INTERLOCK_S, "★ above the ceiling MUST clamp");
    eq_clamp(0xFFFFFFFFu,             MP_PA_INTERLOCK_S, "★ no integer path around the ceiling");
    /* The absolute value is pinned by check_keydown_caps.py, an order-only prerequisite of the build. Do not re-pin it
     * here: one source, one gate. */
    printf("  --   MP_PA_INTERLOCK_S = %u s (the ONLY hard limit); its value is gated by check_keydown_caps.py\n",
           MP_PA_INTERLOCK_S);

    printf("\n%s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}

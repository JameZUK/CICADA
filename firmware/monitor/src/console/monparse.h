/* monparse.h — the monitor's number parsing and the TX key-down clamp, shared between the firmware
 * and the host self-check `make parse`, so the test exercises the shipped code, not a copy (the
 * ambe_layout.h pattern).
 *
 * Why these three are worth a test:
 *
 *   parse_num  — hex by default. `ptt freq 436325` parses as 0x436325 = 4,416,293 kHz, which is why
 *                main.c's `ptt freq` range-checks its argument before arming.
 *   parse_dec  — decimal-first. It accepts `d123` / `123` / `0x7b`; the test pins all three forms,
 *                because the `d` prefix used by parse_num must not break it (a `d60` that fell back
 *                to the default would silently shorten a listen window).
 *   clamp_keydown — a TX-safety limit: the ceiling on PA-on time. A silent change here is a
 *                thermal/regulatory problem, not a cosmetic one.
 *
 * Note: the two parsers deliberately disagree, and that is not a bug to fix here. About 50
 *   duration/count arguments use parse_num's documented hex-default CLI semantics; flipping them
 *   would silently redefine 50 commands for every existing script. The contract: the `d` prefix
 *   works everywhere, so prefer it for every duration/count. */
#ifndef MONPARSE_H
#define MONPARSE_H
#include <stdint.h>

static inline int mp_is_sp(char c){ return c==' '||c=='\t'; }

/* Parse a token as HEX by default; `0x` = hex, a leading `d` = decimal. *ok = "any digits seen".
 * Stops at whitespace; any other character is a parse FAILURE (*ok=0, returns 0). */
static inline uint32_t mp_parse_num(const char *s, int *ok)
{
    uint32_t v=0; int any=0, hex=1;
    if (s[0]=='0'&&(s[1]=='x'||s[1]=='X')) s+=2;
    else if (s[0]=='d') { hex=0; s++; }
    while (*s && !mp_is_sp(*s)) {
        char c=*s++; uint32_t d;
        if (c>='0'&&c<='9') d=(uint32_t)(c-'0');
        else if (hex&&c>='a'&&c<='f') d=(uint32_t)(c-'a'+10);
        else if (hex&&c>='A'&&c<='F') d=(uint32_t)(c-'A'+10);
        else { *ok=0; return 0; }
        /* An overflow is a parse failure, not a wrap: a wrapped `rf apccap 1000000ff` would keep the last 8 digits
         * (0xFF = no cap) and pass the range check, and `dmrid 0x100000001` would write ID 1 to flash. */
#ifndef MP_FAULT_NUM_WRAPS     /* fault injection (R-C3): an overflow wraps */
        if (hex ? (v >> 28) != 0u : v > (0xFFFFFFFFu - d) / 10u) { *ok=0; return 0; }
#endif
        v = hex ? (v<<4)|d : v*10u+d; any=1;
    }
    /* Sticky: a parse only ever clears the flag. Callers share one flag across arguments (`sct wflash`: addr then n on
     * one `o`); with `*ok=any` a good second argument would erase the first one's failure, and `sct wflash 1g000 10`
     * would write 16 bytes to SCT flash at 0x000000. Every caller initialises it to 1. */
#ifndef MP_FAULT_OK_OVERWRITTEN     /* fault injection (R-C3): a later good argument clears the failure */
    if(!any) *ok=0;
#else
    *ok=any;
#endif
    return v;
}

/* Decimal-first parse for kHz freqs, durations and counts. Accepts `d123`, `123` and `0x7b`.
 * The `d` skip is gated on a following digit so it cannot swallow a real token. Accepting an explicit
 * `0x` does not reintroduce the hazard being avoided (bare digits meaning hex); it only removes a
 * silent wrong answer ("0x40" parsing as 0).
 * The whole token or the default, as mp_parse_num does: a token ends at NUL or a space; anything else
 * in it (`30s`, `1e3`), no digits, or a value past 32 bits returns the caller's `def`, which the
 * callers use as their "refused" marker. */
/* The "refused" marker for an argument that keys or tunes. A default that is itself a live value
 * (0 -> "use the current channel", 5 -> five seconds, 145500 -> a VHF carrier) turns a refused token
 * into a working command (`hw atx 439.000` would key an FM over on a frequency nobody typed). Pass
 * MP_DEC_BAD and refuse on it. */
#define MP_DEC_BAD 0xFFFFFFFFu
/* a token that is meant as a number (digit, or the explicit `d`/`0x` forms), so a keyword loop can refuse a bad number
 * without refusing a word it does not know */
static inline int mp_is_numtok(const char *s){ return (s[0]>='0'&&s[0]<='9') || (s[0]=='d' && s[1]>='0' && s[1]<='9'); }
static inline uint32_t mp_parse_dec(const char *s, uint32_t def)
{
    if (s[0]=='d' && s[1]>='0' && s[1]<='9') s++;
    else if (s[0]=='0' && (s[1]=='x'||s[1]=='X')) {
        s+=2; uint32_t h=0; int anyh=0;
        for(;;){ char c=*s; uint32_t d;
            if      (c>='0'&&c<='9') d=(uint32_t)(c-'0');
            else if (c>='a'&&c<='f') d=(uint32_t)(c-'a'+10);
            else if (c>='A'&&c<='F') d=(uint32_t)(c-'A'+10);
            else break;
            if (h >> 28) return def;                     /* a ninth hex digit: past 32 bits */
            h=(h<<4)|d; anyh=1; s++; }
        return (anyh && (*s==0 || mp_is_sp(*s))) ? h : def;
    }
    uint32_t v=0; int any=0;
    while(*s>='0'&&*s<='9'){
        uint32_t d=(uint32_t)(*s-'0');
        if (v > (0xFFFFFFFFu - d) / 10u) return def;     /* past 32 bits */
        v=v*10u+d; s++; any=1; }
    return (any && (*s==0 || mp_is_sp(*s))) ? v : def;
}

/* The one TX-duration constant in the firmware (R-B2).
 *
 * The 5-minute PA interlock is the only hard limit. Nothing else clamps a duration to anything
 * smaller: `rf keydown` defaults to the interlock, the TOT ships off, and RX has no cap at all. A hold
 * request is clamped to the interlock only because the interlock would cut it there anyway: the same
 * number, not a second limit. Do not add another duration limit: several limits on different clocks
 * (a TOT on DWT_CYCCNT, which wraps at 35.79 s, cannot even measure a long key) end a test at whichever
 * trips first, silently.
 *
 * The value is pinned: check_keydown_caps.py fixes it at 300 s (INTERLOCK_PIN_S), so moving the PA runaway
 * threshold takes a reviewed change to the gate as well as to this line.
 *
 * Warning: this is also a crypto bound, and the reason the interlock may not simply be removed. The
 *   AESFH superframe counter is 12 bits (voice_session.c: (tx->sfc + 1) & 0xfff) and the session key
 *   is derived once at key-up, so an over of 4096 superframes x 360 ms = 1474.6 s reuses its own
 *   keystream (crypto-core/test_sfc_wrap.c demonstrates it: c1^c2 == p1^p2). 300 s leaves 4.9x
 *   margin. check_keydown_caps.py fails the build if that margin ever drops below 4x.
 *
 * Note: the number a caller passes is the hold loop, not PA-on time. Arming keys the PA before the
 *   loop starts, so real PA-hot is longer (measured: `d10` -> ~11.8 s). `hw txlast` reports the truth. */
#define MP_PA_INTERLOCK_S  300u                          /* 5 min: the only hard limit */
#define PA_HOT_MAX_MS      (MP_PA_INTERLOCK_S * 1000u)   /* the SysTick PA supervisor's threshold (io.inc.c) */

/* Clamp a requested key-down to the interlock. Not a second limit: the same one, refusing to promise
 * a duration the interlock would cut. The 1 s floor only stops a zero-length key. */
static inline uint32_t mp_clamp_keydown(uint32_t secs)
{
    if (secs > MP_PA_INTERLOCK_S) secs = MP_PA_INTERLOCK_S;
    if (secs < 1u)                secs = 1u;
    return secs;
}

#endif /* MONPARSE_H */

/* ztext.h — the decoder for the console text tools/ztext.py compresses at build time.
 *
 * The build rewrites each `puts_("literal")` of the preprocessed unit to `puts_z(<offset>)` and prepends the tables
 * this decoder reads: g_zt_txt (every string as a code sequence ending in 0), g_zt_sym (one row per symbol: a pair of
 * symbols, or (byte, 0) for a literal byte) and the constants ZT_ESC and ZT_DEPTH_NEED. puts_z prints exactly the bytes
 * of the literal it replaced, one putc_ per byte in the same order, so the console output is unchanged; ztextcheck
 * decodes every rewritten call on the host with this same file and compares it with the call's own literal.
 *
 * Included by io.inc.c right after puts_ when the unit is built through ztext (MON_ZTEXT), and by the round-trip host
 * program, which supplies its own putc_. Needs: putc_(char), uint8_t / uint16_t, and the generated tables.
 *
 * Cost and threads: about 20 instructions per printed byte on top of the putc_ it makes anyway (one table row per byte
 * and one per pair above it), on whichever thread prints; no lock, no allocation. The stack is a fixed ZT_DEPTH
 * half-words, and the generator refuses a table that would need more (static assert below). R-U3 keeps console output
 * out of the radio loops; a radio path that prints (a refusal before a key, a report after one) pays the same small
 * cost per byte. The tables live in flash past the no-wait-state 256 KB, which is fine for console text.
 *
 * A code is one byte below ZT_ESC, or two bytes: a prefix ZT_ESC..255 and a second byte; symbol id = (prefix - ZT_ESC
 * + 1) << 8 | second byte. */
#ifndef ZTEXT_H
#define ZTEXT_H

#define ZT_DEPTH 12u                /* the decoder's pending-right stack, in symbols (24 B of stack) */
_Static_assert(ZT_DEPTH_NEED <= ZT_DEPTH, "ztext: a symbol nests deeper than the decoder's stack");

/* print one symbol: walk its tree left first, keeping the right halves still to print on a small stack */
static void zt_emit(unsigned s)
{
    uint16_t st[ZT_DEPTH];
    unsigned n = 0;
    for (;;) {
        const uint16_t a = g_zt_sym[s][0], b = g_zt_sym[s][1];
        if (b) {
#ifndef ZT_FAULT_DROP_RIGHT         /* fault injection (R-C3): the right half of every pair is lost */
            st[n++] = b;
#endif
            s = a;
            continue;
        }
        putc_((char)a);
        if (!n) return;
        s = st[--n];
    }
}

/* print the string at offset `off` of g_zt_txt: the replacement for puts_("...") */
static void puts_z(unsigned off)
{
    const uint8_t *p = &g_zt_txt[off];
    unsigned c;
    while ((c = *p++) != 0u) {
        if (c >= (unsigned)ZT_ESC) c = ((c - (unsigned)ZT_ESC + 1u) << 8) | *p++;
        zt_emit(c);
    }
}

#endif

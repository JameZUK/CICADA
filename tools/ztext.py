#!/usr/bin/env python3
"""ztext — compress the console text the firmware prints through puts_(), at build time, with byte-identical output.

The monitor prints about 112 KB of string literals through puts_(), nearly a quarter of the image. This tool stores
them as a dictionary-coded token stream instead (about 58 KB, and a 10 KB table), and a decoder of about 100 bytes
(src/platform/ztext.h) prints them back character for character. The source keeps plain literals: `puts_("rf: locked\\n")` stays readable and greppable, and
every gate that reads a literal from the source reads what it always read.

HOW IT FITS THE BUILD (firmware/monitor/Makefile, the monitor.elf and release rules)
  1. gcc -E -DMON_ZTEXT main.c   -> main.i, the whole amalgamation preprocessed (macros expanded, comments gone).
  2. ztext.py build main.i main.z.i --manifest main.zt.json
     rewrites, in main.i only, each call whose argument is a string literal (or a conditional choosing between string
     literals) from `puts_("text")` to `puts_z(<offset>)`, and prepends the generated tables. Nothing else in the file
     changes: the rewrite works on C tokens, and the token stream outside the rewritten calls is checked equal.
  3. gcc main.z.i  (a .i file is compiled without preprocessing again; its line markers keep every diagnostic and
     debug line pointing at the original file and line).
  Compiling the unmodified main.i gives the same binary, byte for byte, as compiling main.c (ztextcheck proves it on
  every build), so step 2 is the only change. Why a rewrite of the preprocessed unit, and not the alternatives:
  a macro cannot turn a string literal into an offset; a post-link pass would have to relocate code that loads string
  addresses; rewriting the source itself would lose the plain literals. The preprocessed unit is the one place where
  every call is visible with its final text (macros expanded, #if branches chosen, release or bench), so the table
  always matches the image it is linked into.

THE ENCODING (decoded by src/platform/ztext.h)
  Each string is a sequence of codes ending in 0. A code is one byte (1..ZT_ESC-1, never 8), or two bytes: a prefix
  ZT_ESC..255 and a byte 9..255. A code names a symbol: an entry of g_zt_sym, a pair (a, b) of symbols, or (byte, 0)
  for a literal byte. Symbols are built by byte-pair merging (most frequent adjacent pair first, ties broken by the
  smaller pair, so the output is a function of the input only); the most used symbols get the one-byte codes. The
  byte 0x08 never appears in the table's right halves or the text, so no word of either reads as a flash code
  address (check_hot_flash.py treats such words as function pointers).
  The call passes the offset as an integer: `movw r0, #off` is 4 bytes, where loading a string's address took a
  2-byte load and a 4-byte literal-pool word. Offsets stay below 64 KB to keep that form; past it the tool still
  works (a longer constant load) and says so.

Usage:
  ztext.py build <in.i> <out.i> [--manifest <m.json>] [--like <ref.json>]
                                                        the build step. The manifest records the table, every string's
                                                        code and offset, and every rewritten call; a rebuild from the
                                                        same strings by the same tool reuses its table (the merging takes
                                                        ~12 s). --like lays the strings out on a reference build's table
                                                        and offsets (the release on the bench image: layout_like).
                                                        Env ZTEXT_FAULT=flip plants a wrong code in one string: the round
                                                        trip must then fail (R-C3).
  ztext.py roundtrip <out.i> <m.json> <c-file>          write the host program that decodes every rewritten call's
                                                          offset with ztext.h and compares it with the call's own
                                                          literal, as the host C compiler reads it
  ztext.py has <elf> <bin> <text>                       exit 0 when <text> is in the image: in its plain bytes or in
                                                          its decoded console text (for the release check)
  ztext.py dump <elf>                                   print every decoded console string of an image, one per line
  ztext.py --selftest                                   tokenizer, rewrite, invariance and codec tests, each with a
                                                          planted fault that must be caught
"""
import heapq
import json
import os
import re
import subprocess
import sys

ZT_LIMIT_OFF = 0x10000      # offsets below this load with one movw
ZT_MAX_NEED = 12            # deepest pending-right stack a symbol may need (ztext.h: ZT_DEPTH, static-asserted)
ZT_SYM_MAX = 0x1000         # symbol ids stay below this (ZT_PREFIX_MAX prefixes of 247 ids each)
ZT_PREFIX_MAX = 15          # two-byte code prefixes tried (ZT_ESC = 256 - prefixes)
ZT_LO_MIN = 9               # a two-byte code's second byte, and so every id's low byte above 255, is 9..255: never 0
                            # (end) or 8. An id whose high byte is 8 therefore has a low byte of 9 or more, and a
                            # table word holding it reads as 0x0809xxxx or above: past the end of the app's flash.
BANNED = (0, 8)             # one-byte codes never used: 0 ends a string, 8 would make a flash-address-shaped word
MIN_PAIR = 4                # a merge must replace at least this many pairs (a table entry costs 4 bytes)

TOK = re.compile(r'''
   (?P<ws>[ \t\r\n\f\v]+)
 | (?P<dir>^[ \t]*\#[^\n]*)
 | (?P<str>(?:u8|[LuU])?"(?:[^"\\\n]|\\.)*")
 | (?P<chr>[LuU]?'(?:[^'\\\n]|\\.)*')
 | (?P<id>[A-Za-z_$][A-Za-z0-9_$]*)
 | (?P<num>\.?[0-9](?:[eEpP][+-]|[A-Za-z0-9_.])*)
 | (?P<p>->|\+\+|--|<<=|>>=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^]=|\.\.\.|\#\#|[^ \t\r\n\f\v])
''', re.M | re.X)


class ZError(Exception):
    pass


# ---------------------------------------------------------------------------------------------------- tokens
def tokenize(text):
    """-> [(kind, value, start, end)] for every token of preprocessed C (whitespace and directives dropped)."""
    out, pos = [], 0
    for m in TOK.finditer(text):
        if m.start() != pos:
            raise ZError("tokenizer: stray text at offset %d: %r" % (pos, text[pos:pos + 40]))
        pos = m.end()
        k = m.lastgroup
        if k not in ("ws", "dir"):
            out.append((k, m.group(), m.start(), m.end()))
    if pos != len(text):
        raise ZError("tokenizer: stopped at offset %d" % pos)
    return out


_SIMPLE = {"n": 10, "t": 9, "r": 13, "a": 7, "b": 8, "f": 12, "v": 11, "e": 27, "\\": 92, '"': 34, "'": 39, "?": 63}


def unescape(lit):
    """the bytes of one plain C string literal token (text decoded as latin-1, so one character is one source byte)."""
    if not (lit.startswith('"') and lit.endswith('"')):
        raise ZError("not a plain string literal: %r" % lit[:40])
    b, out, i = lit[1:-1], bytearray(), 0
    while i < len(b):
        c = b[i]
        if c != "\\":
            out.append(ord(c)); i += 1; continue
        n = b[i + 1]; i += 2
        if n in _SIMPLE:
            out.append(_SIMPLE[n])
        elif n in "01234567":
            v, k = int(n), 1
            while k < 3 and i < len(b) and b[i] in "01234567":
                v = v * 8 + int(b[i]); i += 1; k += 1
            if v > 255:
                raise ZError("octal escape out of range in %r" % lit[:40])
            out.append(v)
        elif n == "x":
            j = i
            while j < len(b) and b[j] in "0123456789abcdefABCDEF":
                j += 1
            if j == i or int(b[i:j], 16) > 255:
                raise ZError("hex escape out of range in %r" % lit[:40])
            out.append(int(b[i:j], 16)); i = j
        else:
            raise ZError("escape \\%s not handled in %r" % (n, lit[:40]))
    return bytes(out)


def _close(toks, i):
    """index of the token closing the bracket at toks[i]."""
    pair = {"(": ")", "[": "]", "{": "}"}
    stack = [pair[toks[i][1]]]
    j = i + 1
    while stack:
        if j >= len(toks):
            raise ZError("unbalanced bracket")
        v = toks[j][1]
        if toks[j][0] == "p":
            if v in pair:
                stack.append(pair[v])
            elif v in (")", "]", "}"):
                if v != stack.pop():
                    raise ZError("mismatched bracket")
        j += 1
    return j - 1


def _top(toks, lo, hi, what):
    """indices of `what` tokens at bracket depth 0 in toks[lo:hi]."""
    out, d = [], 0
    for j in range(lo, hi):
        k, v = toks[j][0], toks[j][1]
        if k != "p":
            continue
        if v in "([{":
            d += 1
        elif v in ")]}":
            d -= 1
        elif d == 0 and v in what:
            out.append(j)
    return out


def plan_arg(toks, lo, hi):
    """-> [(lo, hi, bytes)] the literal runs to replace in toks[lo:hi], or None when this argument is not a choice
    between string literals (a pointer, a call, a mix): the call is then left as it is."""
    while hi - lo >= 2 and toks[lo][1] == "(" and toks[lo][0] == "p" and _close(toks, lo) == hi - 1:
        lo, hi = lo + 1, hi - 1
    if hi <= lo:
        return None
    if all(t[0] == "str" for t in toks[lo:hi]):
        if any(not t[1].startswith('"') for t in toks[lo:hi]):
            return None                      # a wide / u8 literal: not puts_ text
        try:
            data = b"".join(unescape(t[1]) for t in toks[lo:hi])
        except ZError:
            return None
        return [(lo, hi, data.split(b"\0", 1)[0])]       # puts_ stops at the first NUL
    if _top(toks, lo, hi, (",",)):
        return None
    q = _top(toks, lo, hi, ("?",))
    if not q:
        return None
    # the first top-level '?' splits the condition off; its ':' is the first top-level ':' that is not a nested ?:'s
    q0, nest, colon, d = q[0], 0, None, 0
    for j in range(q0 + 1, hi):
        k, v = toks[j][0], toks[j][1]
        if k == "p":
            if v in "([{":
                d += 1
            elif v in ")]}":
                d -= 1
            elif d == 0 and v == "?":
                nest += 1
            elif d == 0 and v == ":":
                if nest == 0:
                    colon = j; break
                nest -= 1
    if colon is None:
        return None
    a = plan_arg(toks, q0 + 1, colon)
    b = plan_arg(toks, colon + 1, hi)
    if a is None or b is None:
        return None
    return a + b


def find_calls(toks):
    """-> [(name_index, [(lo, hi, bytes)])] every puts_ call whose argument is a choice between string literals."""
    out = []
    for i, t in enumerate(toks):
        if t[0] != "id" or t[1] != "puts_" or i + 1 >= len(toks) or toks[i + 1][1] != "(":
            continue
        if i > 0 and toks[i - 1][1] in (".", "->"):
            continue
        c = _close(toks, i + 1)
        runs = plan_arg(toks, i + 2, c)
        if runs:
            out.append((i, runs))
    return out


# ---------------------------------------------------------------------------------------------------- codec
class Codec:
    """the symbol table and the code of every string. Built by byte-pair merging; decoded by ztext.h."""

    def __init__(self, strings, build=True):
        self.strings = list(strings)                     # distinct byte strings, in first-use order
        if build:
            self._build()

    @classmethod
    def from_manifest(cls, m):
        """the table and codes a previous build wrote (the cache, and the release build's reference)."""
        c = cls([bytes.fromhex(x) for x in m["strings"]], build=False)
        c.sym = [tuple(r) for r in m["sym"]]
        c.esc, c.need, c.nsym, c.rules = m["esc"], m["need"], len(c.sym), m["merges"]
        c.codes = [bytes.fromhex(x) for x in m["codes"]]
        return c

    def plain_code(self, data):
        """a code for a string the table was not built from: one literal symbol per byte (correct, not small)."""
        lit = {a: i for i, (a, b) in enumerate(self.sym) if i and a and not b}
        o = bytearray()
        for ch in data:
            if ch not in lit:
                raise ZError("byte 0x%02x is not in the reference table (rebuild the bench image)" % ch)
            i = lit[ch]
            o += bytes((i,)) if i < 256 else bytes((self.esc + (i >> 8) - 1, i & 0xFF))
        return bytes(o)

    def _build(self):
        seqs = [list(s) for s in self.strings]
        need = {b: 0 for s in seqs for b in s}          # provisional symbol -> stack need (literal bytes: 0)
        rules = {}                                       # provisional id (>= 256) -> (a, b)
        nxt = 256
        cnt, where, changed = {}, {}, {}                 # changed: pair -> its count before this merge

        def add(si, sgn):
            s = seqs[si]
            for x, y in zip(s, s[1:]):
                p = (x, y)
                c0 = cnt.get(p, 0)
                if p not in changed:
                    changed[p] = c0
                c = c0 + sgn
                if c:
                    cnt[p] = c
                else:
                    del cnt[p]
                if sgn > 0:
                    where.setdefault(p, set()).add(si)
        for si in range(len(seqs)):
            add(si, 1)
        changed.clear()
        heap = [(-c, p) for p, c in cnt.items()]
        heapq.heapify(heap)
        nlit = len(need)
        cap = ZT_SYM_MAX - 2 * len(BANNED) - 9 * 8 - nlit - 8   # ids lost to holes, kept well clear of the cap
        snaps = []
        while heap and len(rules) < cap:
            negc, p = heapq.heappop(heap)
            c = cnt.get(p, 0)
            if c != -negc:
                continue                                   # stale: every change of a count pushed the new count
            if c < MIN_PAIR:
                break
            a, b = p
            nd = max(1 + need[a], need[b])
            if nd > ZT_MAX_NEED:
                continue                                   # never merged; its count stays, but it is not pushed again
            sym = nxt; nxt += 1
            rules[sym] = p; need[sym] = nd
            touched = sorted(where.pop(p, ()))
            for si in touched:
                add(si, -1)
                s, o, k = seqs[si], [], 0
                while k < len(s):
                    if k + 1 < len(s) and s[k] == a and s[k + 1] == b:
                        o.append(sym); k += 2
                    else:
                        o.append(s[k]); k += 1
                seqs[si] = o
                add(si, 1)
            for q in sorted(changed):                      # push the pairs whose count this merge changed
                c = cnt.get(q, 0)
                if c and c != changed[q]:
                    heapq.heappush(heap, (-c, q))
            changed.clear()
            if len(rules) % 64 == 0:
                snaps.append((len(rules), [list(s) for s in seqs]))
        snaps.append((len(rules), [list(s) for s in seqs]))
        # pick the merge count and the number of two-byte prefixes that give the smallest table + text
        best = None
        for r, sq in snaps:
            live = {s for s in need if s < 256} | {s for s in rules if s < 256 + r}
            use = {}
            for s in sq:
                for x in s:
                    use[x] = use.get(x, 0) + 1
            order = sorted(live, key=lambda x: (-use.get(x, 0), x))
            for k in range(1, ZT_PREFIX_MAX + 1):
                esc = 256 - k
                n1 = esc - 1 - (1 if 8 < esc else 0)     # one-byte codes 1..esc-1 minus the banned 8
                if len(order) > n1 + k * (256 - ZT_LO_MIN):
                    continue
                text = sum(use.get(x, 0) * (1 if i < n1 else 2) for i, x in enumerate(order)) + len(sq)
                nid = 256 + k * 256 if len(order) > n1 else esc
                total = text + 4 * nid
                if best is None or total < best[0]:
                    best = (total, r, k, sq, order)
        _, r, k, sq, order = best
        self.esc = 256 - k
        # final ids: one-byte codes first (skipping 0 and 8), then (prefix, lo) pairs
        ids, nid = [], 1
        for x in order:
            while True:
                if nid < self.esc:
                    if nid in BANNED:
                        nid += 1; continue
                    ids.append(nid); nid += 1; break
                if nid < 256:
                    nid = 256 + ZT_LO_MIN; continue
                if (nid & 0xFF) < ZT_LO_MIN:
                    nid = (nid & ~0xFF) + ZT_LO_MIN; continue
                ids.append(nid); nid += 1; break
        idof = dict(zip(order, ids))
        top = max(ids, default=0)                        # a unit with no literal calls has no symbols at all
        if top >= ZT_SYM_MAX or (top >> 8) > k:
            raise ZError("symbol ids reached 0x%x (cap 0x%x, %d prefixes)" % (top, ZT_SYM_MAX, k))
        self.nsym = top + 1
        self.sym = [(0, 0)] * self.nsym
        self.sym[0] = (self.esc, 0)                      # never decoded (code 0 ends a string): the image readers' ZT_ESC
        for x, i in idof.items():
            if x < 256:
                self.sym[i] = (x, 0)
            else:
                a, b = rules[x]
                self.sym[i] = (idof[a], idof[b])
        self.need = max((need[x] for x in order), default=0)
        self.codes = []
        for s in sq:
            o = bytearray()
            for x in s:
                i = idof[x]
                if i < 256:
                    o.append(i)
                else:
                    o += bytes((self.esc + (i >> 8) - 1, i & 0xFF))
            self.codes.append(bytes(o))
        self.rules = r

    def decode(self, code):
        """the bytes `code` prints (an independent Python decoder, used by the selftest and `dump`)."""
        return decode(self.sym, self.esc, code)


def decode(sym, esc, code):
    out, i = bytearray(), 0
    while i < len(code) and code[i]:
        c = code[i]; i += 1
        if c >= esc:
            c = ((c - esc + 1) << 8) | code[i]; i += 1
        st = [c]
        while st:
            s = st.pop()
            a, b = sym[s]
            if b:
                st.append(b); st.append(a)
            else:
                out.append(a)
    return bytes(out)


def layout(codec):
    """-> (blob, offset of each string): the strings in first-use order, each ending in 0."""
    blob, offs = bytearray(), []
    for code in codec.codes:
        offs.append(len(blob))
        blob += code + b"\0"
    return bytes(blob), offs


def layout_like(ref, strings):
    """-> (codec, blob, offsets) for `strings` laid out on a reference build (the release on the bench image): the same
    table, every string the reference has at the reference's offset, a reference string this build does not print zeroed
    in place, and a string only this build prints appended. So every call both builds make loads the same constant, and
    the two images differ only where their code does."""
    blob, offs = bytearray(), {}
    ref_off = {}
    for code, data in zip(ref.codes, ref.strings):
        ref_off[data] = len(blob)
        blob += code + b"\0"
    keep = set(strings)
    for code, data in zip(ref.codes, ref.strings):
        if data not in keep:
            o = ref_off[data]
            blob[o:o + len(code)] = bytes(len(code))
    out = Codec(strings, build=False)
    out.sym, out.esc, out.need, out.nsym, out.rules = ref.sym, ref.esc, ref.need, ref.nsym, ref.rules
    out.codes = []
    ref_code = dict(zip(ref.strings, ref.codes))
    for data in strings:
        if data in ref_off:
            offs[data] = ref_off[data]
            out.codes.append(ref_code[data])
        else:
            code = ref.plain_code(data)
            offs[data] = len(blob)
            blob += code + b"\0"
            out.codes.append(code)
    return out, bytes(blob), [offs[d] for d in strings]


def prelude(codec, blob, fault=False):
    """the C text prepended to the rewritten unit (and read back by the round trip)."""
    rows = ",".join("{%d,%d}" % ab for ab in codec.sym)
    data = bytearray(blob)
    if fault:                                             # R-C3: the first one-byte code that starts a string, changed
        i = 0
        while i < len(data):
            if data[i] and data[i] < codec.esc:
                data[i] = 1 if data[i] != 1 else 2
                break
            i = data.index(0, i) + 1                      # the next string (a 0 never sits inside a two-byte code)
    txt = ",".join(str(b) for b in data)
    return ("# 1 \"<console text tables: tools/ztext.py>\"\n"
            "/* ZTEXT-BEGIN generated by tools/ztext.py: %d strings, %d symbols, %d merges, text %d B */\n"
            "static void puts_z(unsigned zt_off);\n"
            "enum { ZT_ESC = %d, ZT_DEPTH_NEED = %d };\n"
            "static const unsigned short g_zt_sym[%d][2] = {%s};\n"
            "static const unsigned char g_zt_txt[%d] = {%s};\n"
            "/* ZTEXT-END */\n"
            % (len(codec.strings), codec.nsym, codec.rules, len(blob), codec.esc, codec.need,
               codec.nsym, rows, len(data), txt))


# ---------------------------------------------------------------------------------------------------- build
def _loc(text, pos):
    """'file:line' of text offset pos, from the preprocessor's line markers."""
    head = text.rfind("\n# ", 0, pos)
    if head < 0:
        return "?:?"
    m = re.match(r'# (\d+) "([^"]*)"', text[head + 1:])
    if not m:
        return "?:?"
    return "%s:%d" % (m.group(2), int(m.group(1)) + text.count("\n", head + 1, pos) - 1)


def rewrite(text, fault=False, cache=None, like=None):
    """-> (new text, manifest rows, codec, blob, offsets). `cache`: a previous manifest, reused when it was built from the
    same strings by the same tool; `like`: a reference manifest to lay this build out on (layout_like). Raises ZError
    when the result is not the input outside the calls."""
    toks = tokenize(text)
    calls = find_calls(toks)
    strings, index = [], {}
    for _, runs in calls:
        for _, _, data in runs:
            if data not in index:
                index[data] = len(strings); strings.append(data)
    if like is not None:
        codec, blob, offs = layout_like(Codec.from_manifest(like), strings)
    else:
        if cache is not None and cache.get("tool") == tool_hash() and cache.get("like") is None \
                and cache.get("strings") == [x.hex() for x in strings]:
            codec = Codec.from_manifest(cache)
        else:
            codec = Codec(strings)
        blob, offs = layout(codec)
    edits, rows = [], []
    for ni, runs in calls:
        edits.append((toks[ni][2], toks[ni][3], "puts_z"))
        for lo, hi, data in runs:
            off = offs[index[data]]
            edits.append((toks[lo][2], toks[hi - 1][3], "%du" % off))
            rows.append({"off": off, "lit": " ".join(t[1] for t in toks[lo:hi]), "loc": _loc(text, toks[lo][2])})
    out, pos = [], 0
    for s, e, rep in edits:
        out.append(text[pos:s]); out.append(rep); pos = e
    out.append(text[pos:])
    body = "".join(out)
    check_invariant(toks, calls, tokenize(body))
    codec.calls = len(calls)
    return prelude(codec, blob, fault) + body, rows, codec, blob, offs


def tool_hash():
    """the hash of this file: a cached table is reused only by the tool that made it."""
    import hashlib
    return hashlib.sha256(open(os.path.abspath(__file__), "rb").read()).hexdigest()[:16]


def check_invariant(old, calls, new):
    """the rewritten token stream equals the original with exactly the planned replacements."""
    want, cut = [], {}
    for ni, runs in calls:
        cut[ni] = (ni + 1, "puts_z")
        for lo, hi, _ in runs:
            cut[lo] = (hi, None)
    i = 0
    while i < len(old):
        if i in cut:
            j, rep = cut[i]
            want.append(("id", "puts_z") if rep else ("num", None))
            i = j
        else:
            want.append((old[i][0], old[i][1])); i += 1
    got = [(k, v) for k, v, _, _ in new]
    if len(got) != len(want):
        raise ZError("rewrite changed the token count outside the calls (%d vs %d)" % (len(got), len(want)))
    for g, w in zip(got, want):
        if w[1] is None:
            if g[0] != "num" or not re.fullmatch(r"\d+u", g[1]):
                raise ZError("rewrite: expected an offset, got %r" % (g,))
        elif g != w:
            raise ZError("rewrite changed a token outside the calls: %r -> %r" % (w, g))


def cmd_build(src, dst, manifest, like_path=None):
    text = open(src, encoding="latin-1").read()
    fault = os.environ.get("ZTEXT_FAULT") == "flip"
    cache = None
    if manifest and os.path.exists(manifest) and not like_path:
        try:
            cache = json.load(open(manifest))
        except ValueError:
            cache = None
    like = json.load(open(like_path)) if like_path else None
    out, rows, codec, blob, offs = rewrite(text, fault, cache, like)
    ncalls = codec.calls
    for i, s in enumerate(codec.strings):                # the Python decoder agrees with the encoder, string by string
        if codec.decode(codec.codes[i]) != s or decode(codec.sym, codec.esc, blob[offs[i]:]) != s:
            raise ZError("codec: string %d does not decode to itself" % i)
    with open(dst, "w", encoding="latin-1") as fh:
        fh.write(out)
    raw = sum(len(s) + 1 for s in codec.strings)
    if manifest:
        with open(manifest, "w") as fh:
            json.dump({"tool": tool_hash(), "like": like_path, "calls": ncalls, "esc": codec.esc, "need": codec.need,
                       "merges": codec.rules, "text": len(blob), "raw": raw,
                       "sym": codec.sym, "strings": [x.hex() for x in codec.strings],
                       "codes": [x.hex() for x in codec.codes], "offs": offs, "sites": rows}, fh)
    print("ztext: %d calls (%d literals), %d distinct strings: %d B of text -> %d B coded + %d B table (%d merges, %d "
          "two-byte prefixes, stack %d)%s" % (ncalls, len(rows), len(codec.strings), raw, len(blob), 4 * codec.nsym, codec.rules,
                                    256 - codec.esc, codec.need,
                                    "; laid out on %s" % like_path if like_path else
                                    "; table reused (same strings)" if cache is not None and cache.get("strings") ==
                                    [x.hex() for x in codec.strings] and cache.get("tool") == tool_hash() else ""))
    if len(blob) >= ZT_LIMIT_OFF:
        print("ztext: Note: the coded text is %d B, past 64 KB: offsets above it load with movw+movt (4 B more per "
              "call)" % len(blob))
    return 0


def cmd_roundtrip(zi, manifest, cfile):
    """writes the host program: the prelude read back out of the rewritten unit, the firmware's decoder, and one row per
    rewritten literal holding the literal's own source text, so the host compiler interprets every escape itself."""
    text = open(zi, encoding="latin-1").read()
    a, b = text.find("/* ZTEXT-BEGIN"), text.find("/* ZTEXT-END */")
    if a < 0 or b < 0:
        raise ZError("roundtrip: %s has no ztext prelude" % zi)
    pre = text[text.rfind("\n", 0, a) + 1:b]
    m = json.load(open(manifest))
    if os.environ.get("ZTEXT_FAULT") == "lit" and m["sites"]:   # R-C3: one site's expected text made wrong
        m["sites"][len(m["sites"]) // 2]["lit"] += ' "x"'
    rows = "\n".join("  {%du, %s, \"%s\"}," % (s["off"], s["lit"], s["loc"].replace("\\", "/").replace('"', "'"))
                     for s in m["sites"])
    with open(cfile, "w", encoding="latin-1") as fh:
        fh.write(("/* GENERATED by tools/ztext.py roundtrip: every rewritten puts_ literal, decoded by ztext.h */\n"
                 "#include <stdint.h>\n#include <stdio.h>\n#include <string.h>\n"
                 "static unsigned char g_out[70000]; static unsigned g_n;\n"
                 "static void putc_(char c){ if (g_n < sizeof g_out) g_out[g_n] = (unsigned char)c; g_n++; }\n"
                 + pre + "\n#include \"ztext.h\"\n"
                 "static const struct { unsigned off; const char *lit; const char *loc; } T[] = {\n" + rows + "\n};\n"
                 "int main(void){\n"
                 "  unsigned bad = 0, n = sizeof T / sizeof T[0], bytes = 0;\n"
                 "  for (unsigned i = 0; i < n; i++) {\n"
                 "    g_n = 0; puts_z(T[i].off); size_t L = strlen(T[i].lit); bytes += g_n;\n"
                 "    if (g_n != L || memcmp(g_out, T[i].lit, L)) {\n"
                 "      if (bad++ < 10) printf(\"ztext round trip: MISMATCH at %s (offset %u): %u bytes printed, %u in the literal\\n\",\n"
                 "                             T[i].loc, T[i].off, g_n, (unsigned)L);\n"
                 "    }\n  }\n"
                 "  if (n != NSITES) { printf(\"ztext round trip: %u rows, the manifest has NSITES\\n\", n); return 1; }\n"
                 "  if (bad) { printf(\"ztext round trip: FAILED: %u of %u literals print something else\\n\", bad, n); return 1; }\n"
                 "  printf(\"ztext round trip: PASS: %u literals, %u bytes, each printed exactly as written\\n\", n, bytes);\n"
                 "  return 0;\n}\n").replace("NSITES", str(len(m["sites"]))))
    return 0


# ---------------------------------------------------------------------------------------------------- image readers
def _elf_symbol(elf, name):
    """-> bytes of a defined data symbol in an ELF (via nm + the section's file bytes)."""
    cross = os.environ.get("CROSS", "arm-none-eabi-")
    nm = subprocess.run([cross + "nm", "-S", "--defined-only", elf], capture_output=True, text=True, check=True).stdout
    for line in nm.splitlines():
        f = line.split()
        if len(f) == 4 and f[3] == name:
            addr, size = int(f[0], 16), int(f[1], 16)
            break
    else:
        return None
    data = open(elf, "rb").read()
    import struct
    shoff, = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum = struct.unpack_from("<HH", data, 0x2E)
    for i in range(shnum):
        _, typ, flags, saddr, off, ssize = struct.unpack_from("<IIIIII", data, shoff + i * shentsize)
        if typ == 1 and saddr <= addr < saddr + ssize:
            return data[off + addr - saddr: off + addr - saddr + size]
    return None


def image_strings(elf):
    """-> every decoded console string of the image, or [] when it carries no coded text."""
    txt, sym = _elf_symbol(elf, "g_zt_txt"), _elf_symbol(elf, "g_zt_sym")
    if txt is None or sym is None:
        return []
    import struct
    rows = [struct.unpack_from("<HH", sym, i) for i in range(0, len(sym), 4)]
    esc = rows[0][0]                             # row 0 holds ZT_ESC (Codec: never decoded)
    out, i = [], 0
    while i < len(txt):
        j = i
        while j < len(txt) and txt[j]:
            j += 2 if txt[j] >= esc else 1
        out.append(decode(rows, esc, txt[i:j]))
        i = j + 1
    return out


def cmd_has(elf, binf, needle):
    n = needle.encode()
    if n in open(binf, "rb").read() or any(n in s for s in image_strings(elf)):
        return 0
    return 1


def cmd_dump(elf):
    for s in image_strings(elf):
        sys.stdout.buffer.write(s.replace(b"\n", b"\\n") + b"\n")
    return 0


# ---------------------------------------------------------------------------------------------------- selftest
def selftest():
    ok = True

    def expect(cond, what):
        nonlocal ok
        print("  %s  %s" % ("PASS" if cond else "FAIL", what))
        ok = ok and cond

    # tokenizer: quotes, escapes and char literals do not end a string early
    t = tokenize('f("a\\"b" \'"\' "c");\n# 12 "x.c"\n')
    expect([k for k, *_ in t] == ["id", "p", "str", "chr", "str", "p", "p"], "tokens: an escaped quote, a char '\"'")
    expect(unescape('"\\x41\\101\\n\\e"') == b"AA\n\x1b", "escapes: hex, octal, \\n, \\e")
    expect(b"".join(unescape(x) for x in ('"\\x41"', '"B"')) == b"AB", "adjacent literals join after escapes")
    # call finding: literal, concatenation, nested conditionals; pointers, mixes, members left alone
    src = ('void f(int c, const char *s){ puts_("one\\n"); puts_("t" "wo"); puts_(c ? "y" : (c > 1 ? "z" : "w"));'
           ' puts_(s); puts_(c ? s : "x"); o.puts_("m"); puts_(g("q")); puts_((c, "k")); puts_(L"w"); }')
    toks = tokenize(src)
    calls = find_calls(toks)
    got = [[r[2] for r in runs] for _, runs in calls]
    expect(got == [[b"one\n"], [b"two"], [b"y", b"z", b"w"]], "calls: literal, concatenation, nested ?: (got %r)" % got)
    pt = tokenize('a ? (b ? "1" : "2") : "3"')
    expect([r[2] for r in plan_arg(pt, 0, len(pt))] == [b"1", b"2", b"3"], "a parenthesised arm")
    pt = tokenize('a ? x : "3"')
    expect(plan_arg(pt, 0, len(pt)) is None, "a pointer arm leaves the call plain")
    # the rewrite keeps every other token, and the invariant check catches a stray change (R-C3)
    out, rows, codec, blob, _ = rewrite(src)
    expect("puts_z(" in out and 'puts_(s)' in out and 'o.puts_("m")' in out and 'puts_(c ? s : "x")' in out,
           "rewrite: rewritten calls become puts_z, the rest stay")
    out0, rows0, _, _, _ = rewrite("int x;\n")
    expect(rows0 == [] and out0.endswith("int x;\n"), "a unit with no literal calls builds (an empty table)")
    body = out[out.find("/* ZTEXT-END */") + len("/* ZTEXT-END */\n"):]
    try:
        check_invariant(toks, calls, tokenize(body.replace("puts_(s)", "puts_(t)")))
        expect(False, "invariant: a changed token outside the calls is caught")
    except ZError:
        expect(True, "invariant: a changed token outside the calls is caught")
    # codec: every string round-trips; the text never holds 0x08; banned codes unused; symbols under the cap
    import random
    rnd = random.Random(1)
    words = ["the ", "radio ", "  usage: ", "\n", "PA ", "—", "\b", "key", "\t", "0x", "dmr2 ", "★"]
    corpus = [b"".join(rnd.choice(words).encode() for _ in range(rnd.randint(0, 30))) for _ in range(800)]
    corpus = list(dict.fromkeys(corpus))
    c = Codec(corpus)
    blob, offs = layout(c)
    expect(all(decode(c.sym, c.esc, blob[o:]) == s for o, s in zip(offs, corpus)), "codec: %d strings round-trip" % len(corpus))
    expect(8 not in blob and all(b != 8 and (b >> 8) != 8 for a, b in c.sym), "codec: no 0x08 in the text or the right halves")
    expect(c.nsym < ZT_SYM_MAX and c.need <= ZT_MAX_NEED, "codec: ids under 0x%x, stack need %d <= %d" % (ZT_SYM_MAX, c.need, ZT_MAX_NEED))
    expect(len(blob) < sum(len(s) + 1 for s in corpus), "codec: the coded text is smaller (%d vs %d B)" % (len(blob), sum(len(s) + 1 for s in corpus)))
    c2 = Codec(corpus)
    expect(c2.sym == c.sym and c2.codes == c.codes, "codec: deterministic (two builds, same tables)")
    # the planted fault really changes a string (so the round trip has something to catch)
    fb = prelude(c, blob, fault=True)
    good = prelude(c, blob)
    expect(fb != good, "fault plant: ZTEXT_FAULT=flip changes the table text")
    print("  selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main(argv):
    try:
        if argv[1:2] == ["--selftest"]:
            return selftest()
        if argv[1:2] == ["build"] and len(argv) >= 4:
            man = argv[argv.index("--manifest") + 1] if "--manifest" in argv else None
            like = argv[argv.index("--like") + 1] if "--like" in argv else None
            return cmd_build(argv[2], argv[3], man, like)
        if argv[1:2] == ["roundtrip"] and len(argv) == 5:
            return cmd_roundtrip(argv[2], argv[3], argv[4])
        if argv[1:2] == ["has"] and len(argv) == 5:
            return cmd_has(argv[2], argv[3], argv[4])
        if argv[1:2] == ["dump"] and len(argv) == 3:
            return cmd_dump(argv[2])
    except ZError as e:
        print("ztext: FAILED — %s" % e)
        return 1
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

"""check_bandplan — the band plan matches the PA calibration, no hop crosses bands blind, the hop set changes under g_bus.

THREE PARTS.

PART 1 — THE CONSTANTS. Five numbers in bandplan.inc.c (BP_VHF_LO/HI, BP_UHF_LO/HI, BP_BAND_SPLIT) mirror cal_apc()'s
constants in rf.inc.c, and this gate holds them together: a comment claiming they are checked, with no gate behind it,
is worse than no gate, because it reads as coverage. cal_apc() indexes a per-MHz NAND table clamped at idx 38 (VHF from
136 MHz) and idx 80 (UHF from 400 MHz); OUTSIDE those windows the clamp silently returns the EDGE entry, so the PA is
keyed with a calibration meant for a different frequency — the class of fault that has destroyed a radio.

PART 2 — THE HOP.
A mid-call hop happens WHILE THE PA IS KEYED, and rf_hop_fast() is the path it takes. That path is FAST by
construction: it writes 0x29/0x2A and re-latches, deliberately skipping the VCO calibration, reg 0x05 (sub-band
filter), reg 0x1F (band mux) and DAC0 (the APC). Across the VHF/UHF divide all four are wrong at once, and the APC one
means driving one band's PA with the other band's code.

So two invariants, and neither is visible by reading:
  (a) rf_hop_fast REFUSES a hop that would cross RF_BAND_SPLIT_KHZ, and refuses it BEFORE touching any register -- a
      half-applied cross-band retune is worse than a refused one;
  (b) on a keyed hop it drops the drive to 0, retunes, and re-applies FROM THE NEW FREQUENCY after g_cur_khz has moved.
      The order is the whole point: dac0_apc() clamps against rf_apc_turbo_cap(g_cur_khz), so re-applying before the
      assignment would put the new band's value under the OLD band's ceiling -- a subtler version of the same bug.
And the caller must honour the refusal, or the display reports a channel the radio is not on.

PART 3 — THE HOP SET CHANGES ONLY UNDER g_bus (#179).
The hop set is g_bp, g_hop_mode, g_fh_enabled, g_hopset_n and g_hopset[]. The dwell tick (fh_hop_tick) reads it under
g_bus in two steps — N, the schedule's HMAC, then the channel — so a write between them gives it N from one set and the
channel from the other: past the end of the new set, 0 kHz, and E-0303 (the master after Send to Net, 2 of 6 plan runs,
2026-12-12). The writers ran on the console's idle loop, off the bus. Lexically, per function, it holds:
  (a) every write (=, op=, ++/--) to a hop-set name is inside a k_mutex_lock(&g_bus) .. k_mutex_unlock(&g_bus) span —
      or inside a BUS_HELD helper, every call of which is inside a span; a file-scope initialiser is not a write;
  (b) every `&g_bp` (the plan or a member) is a READ — an argument to a CONST_READERS function (whose parameter this gate
      checks is const), a `const T *x =` initialiser, or the return of a const-returning function — or it is inside a span;
  (c) a function with a span opens and closes it in balance, never returns (or jumps) from inside it;
  (d) the reader refuses what a missed writer would give it: fh_hop_tick names a 0 kHz channel (E-0A01) and returns
      before landing, and hop_freq_hz() reads 0, never past g_hopset[], for an index from a stale N.
Not seen: a write through a pointer the gate cannot see taken (an alias made outside a span) — (b) refuses a non-const
pointer to g_bp being stored at all outside one, and the reader guard (d) names whatever is left.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
RF   = fwsrc.path("rf.inc.c")
CALF = fwsrc.path("calfmt.h")   # RF_BAND_SPLIT_KHZ + the APC formula (cf_apc) live here
BP   = fwsrc.path("bandplan.inc.c")
DMR  = fwsrc.path("mode_dmr.inc.c")
BPS  = fwsrc.path("bandplan_store.inc.c")   # mastership's boot init

err = []


def need(cond, msg):
    if not cond:
        err.append(msg)
    return cond


def strip_comments(src):
    """Blank out C comments, keeping length and newlines. The wiring checks below match CODE, and a
    commented-out call is UNWIRED -- the trap check_vocoder_tone.py shipped without and had to be
    taught. String literals are respected so a "/*" inside one cannot start a comment."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            q = c; out.append(c); i += 1
            while i < n:
                out.append(src[i])
                if src[i] == '\\' and i + 1 < n:
                    i += 1
                    if i < n: out.append(src[i])
                elif src[i] == q:
                    i += 1; break
                else:
                    i += 1
            continue
        if c == '/' and i + 1 < n and src[i + 1] == '*':
            j = src.find('*/', i + 2); j = n if j < 0 else j + 2
            out.append(''.join('\n' if ch == '\n' else ' ' for ch in src[i:j])); i = j; continue
        if c == '/' and i + 1 < n and src[i + 1] == '/':
            j = src.find('\n', i); j = n if j < 0 else j
            out.append(' ' * (j - i)); i = j; continue
        out.append(c); i += 1
    return ''.join(out)


def body_of(code, name):
    """Brace-balanced body of `static <type> name(...)`, or None."""
    m = re.search(r"^static\s+[A-Za-z_][\w \t*]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{",
                  code, re.M)
    if not m:
        return None
    i, depth = m.end() - 1, 0
    while i < len(code):
        if code[i] == '{': depth += 1
        elif code[i] == '}':
            depth -= 1
            if depth == 0:
                return code[m.end():i]
        i += 1
    return None


# ---- PART 3: the hop set changes only under g_bus (#179) -----------------------------------------------------------------
HOPSET = ("g_bp", "g_hop_mode", "g_fh_enabled", "g_hopset_n", "g_hopset")
# helpers that write the hop set FOR a caller holding the bus: every call of one must be inside a span
BUS_HELD = ("bp_set_single",)
# functions taking the plan by CONST pointer: `&g_bp` passed to one is a read (their parameter is checked const below)
CONST_READERS = ("bp_bands_on_of", "bp_range_in", "bp_check_of", "bp_blob_of", "bpc_put", "plan_show_ranges",
                 "bpw_advert_of", "bpw_push_of")
_HS = r"(?:" + "|".join(HOPSET) + r")"
_WRITE = re.compile(r"(?<![\w.>])(" + _HS + r")\b((?:\s*(?:\.\s*\w+|\[[^\]]*\]))*)\s*(?:=(?!=)|\+=|-=|\|=|&=|\^=|<<=|>>=|\+\+|--)"
                    r"|(?:\+\+|--)\s*(" + _HS + r")\b")
_ADDR  = re.compile(r"&\s*g_bp\b")
_LOCK  = re.compile(r"\bk_mutex_lock\s*\(\s*&\s*g_bus\s*\)")
_UNLK  = re.compile(r"\bk_mutex_unlock\s*\(\s*&\s*g_bus\s*\)")
_EXIT  = re.compile(r"\b(?:return|goto)\b")


def _blank_strings_defines(code):
    """String/char literal contents and #define lines blanked (length kept): neither may count as braces or code."""
    code = re.sub(r'"(?:[^"\\\n]|\\.)*"', lambda m: '"' + " " * (len(m.group(0)) - 2) + '"', code)
    code = re.sub(r"'(?:[^'\\\n]|\\.)*'", lambda m: "'" + " " * (len(m.group(0)) - 2) + "'", code)
    return re.sub(r"^[ \t]*#[ \t]*define\b[^\n]*(?:\\\n[^\n]*)*", lambda m: re.sub(r"[^\n]", " ", m.group(0)), code, flags=re.M)


def _functions(code):
    """[(name, sig_start, body_start, body_end)] for every top-level function definition: a `{` at depth 0 whose
    preceding token is the `)` of a parameter list."""
    out, depth, i, n, last_top = [], 0, 0, len(code), 0
    while i < n:
        c = code[i]
        if c == "{":
            if depth == 0:
                j = i - 1
                while j >= 0 and code[j].isspace(): j -= 1
                if j >= 0 and code[j] == ")":
                    pd, k = 0, j
                    while k >= 0:
                        if code[k] == ")": pd += 1
                        elif code[k] == "(":
                            pd -= 1
                            if pd == 0: break
                        k -= 1
                    # the name before the `(`, scanned BACKWARDS: a regex over code[:k] re-reads the file from its start
                    # for every function (quadratic — 10 s a run, so the selftest's ~75 runs neared its 900 s budget)
                    q = k - 1
                    while q >= 0 and code[q].isspace(): q -= 1
                    w = q
                    while w >= 0 and (code[w].isalnum() or code[w] == "_"): w -= 1
                    name = code[w + 1:q + 1]
                    if name and name not in ("if", "while", "for", "switch", "sizeof", "__attribute__"):
                        d2, e = 0, i
                        while e < n:
                            if code[e] == "{": d2 += 1
                            elif code[e] == "}":
                                d2 -= 1
                                if d2 == 0: break
                            e += 1
                        out.append((name, last_top, i + 1, e))
                        i = e + 1; last_top = i; continue
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0: last_top = i + 1
        elif c == ";" and depth == 0:
            last_top = i + 1
        i += 1
    return out


def _depth(body, pos):
    """The g_bus span depth at offset pos of a body: locks before it minus unlocks before it."""
    pre = body[:pos]
    return len(_LOCK.findall(pre)) - len(_UNLK.findall(pre))


def _callee(body, pos):
    """The function whose argument list encloses offset pos, or None."""
    pd, k = 0, pos - 1
    while k >= 0:
        ch = body[k]
        if ch == ")": pd += 1
        elif ch == "(":
            if pd == 0:
                m = re.search(r"(\w+)\s*$", body[:k])
                return m.group(1) if m else None
            pd -= 1
        elif ch in ";{}" and pd == 0:
            return None
        k -= 1
    return None


def _stmt_prefix(body, pos):
    k = max(body.rfind(";", 0, pos), body.rfind("{", 0, pos), body.rfind("}", 0, pos))
    return body[k + 1:pos]


def part3():
    files = fwsrc.glob("*.inc.c") + [fwsrc.path("main.c")]
    funcs, calls_held = {}, []
    for f in files:
        rel = os.path.basename(f)
        code = _blank_strings_defines(strip_comments(open(f).read()))
        fns = _functions(code)
        spans = [(b0, b1) for (_, _, b0, b1) in fns]
        def inside(p):
            return any(b0 <= p < b1 for (b0, b1) in spans)
        # (a)/(b) outside any function: a file-scope initialiser only
        for m in list(_WRITE.finditer(code)) + list(_ADDR.finditer(code)):
            if inside(m.start()): continue
            line = code[code.rfind("\n", 0, m.start()) + 1: code.find("\n", m.start())]
            if m.re is _WRITE and re.match(r"\s*static\b[^;(]*\b" + _HS + r"\s*(?:\[[^\]]*\])?\s*=", line): continue
            if m.re is _ADDR and re.match(r"\s*static\b", line) and "(" not in line.split("&")[0]: continue
            err.append("%s: `%s` outside any function the gate can see — PART 3 cannot place it in a g_bus span"
                       % (rel, m.group(0).strip()))
        for (name, s0, b0, b1) in fns:
            body, sig = code[b0:b1], code[s0:b0]
            funcs.setdefault(name, []).append((rel, sig))
            items = 0
            for m in _WRITE.finditer(body):
                items += 1
                if name in BUS_HELD or _depth(body, m.start()) > 0: continue
                err.append("%s %s(): `%s` writes the hop set outside a g_bus span — the dwell tick can read N from the old set\n"
                           "        and the channel from the new one, and land on 0 kHz (#179; rtc_hop.inc.c, the hop set's declaration)"
                           % (rel, name, m.group(0).strip()))
            for m in _ADDR.finditer(body):
                callee = _callee(body, m.start())
                pre = _stmt_prefix(body, m.start())
                if callee in CONST_READERS: continue
                if re.match(r"\s*const\s+\w+\s*\*\s*\w+\s*=", pre): continue
                if re.match(r"\s*return\b", pre) and re.search(r"\bstatic\s+const\b", sig): continue
                items += 1
                if re.match(r"\s*(?:const\s+)?\w+\s*\*\s*\w+\s*=", pre) and not re.match(r"\s*const\b", pre):
                    err.append("%s %s(): a non-const pointer to g_bp is stored (`%s&g_bp`) — a write through it can land outside any\n"
                               "        g_bus span, where the gate cannot follow it; pass &g_bp to the writer inside the span" % (rel, name, pre.strip()))
                    continue
                if name in BUS_HELD or _depth(body, m.start()) > 0: continue
                err.append("%s %s(): `&g_bp` reaches %s outside a g_bus span — not a CONST_READERS read, so it can write the hop set\n"
                           "        while the dwell tick reads it (#179)" % (rel, name, (callee + "()") if callee else "a non-call use"))
            for h in BUS_HELD:
                for m in re.finditer(r"\b" + h + r"\s*\(", body):
                    items += 1
                    calls_held.append(h)
                    if _depth(body, m.start()) <= 0:
                        err.append("%s %s(): %s() writes the hop set for a caller holding g_bus, and is called outside a span"
                                   % (rel, name, h))
            # (c) span hygiene in every function that touches the hop set and takes the bus
            if items and _LOCK.search(body):
                d, pos = 0, 0
                toks = sorted([(m.start(), +1) for m in _LOCK.finditer(body)] + [(m.start(), -1) for m in _UNLK.finditer(body)]
                              + [(m.start(), 0) for m in _EXIT.finditer(body)])
                for (p, t) in toks:
                    if t == 0:
                        if d > 0:
                            err.append("%s %s(): returns (or jumps) from inside a g_bus span — the bus stays held" % (rel, name))
                            break
                        continue
                    d += t
                    if d < 0:
                        err.append("%s %s(): k_mutex_unlock(&g_bus) without its lock" % (rel, name)); break
                if d > 0:
                    err.append("%s %s(): a g_bus span is opened and never closed" % (rel, name))
    for h in BUS_HELD:
        need(h in funcs and calls_held.count(h) >= 1,
             "PART 3: BUS_HELD helper %s() is not defined or never called — the list is stale" % h)
    for r in CONST_READERS:
        sigs = funcs.get(r, [])
        need(sigs and all(re.search(r"\bconst\s+(?:bandplan_t|bp_range_t)\s*\*", sg) for (_, sg) in sigs),
             "PART 3: %s() is a CONST_READERS entry but its plan parameter is not `const bandplan_t *` / `const bp_range_t *`\n"
             "        — `&g_bp` passed to it is then a write the gate waves through" % r)
    # (d) the reader refuses what a missed writer gives it
    tick = body_of(strip_comments(open(DMR).read()), "fh_hop_tick") or ""
    g = re.search(r"if\(ctr == g_fh_last_ctr\) return;\s*if\(!net_khz\)\{\s*"
                  r"if\(g_fh_nochan_ctr != ctr\)\{ g_fh_nochan_ctr = ctr; g_fh_nochan\+\+; fault_note\(E_FH_NOCHAN,[^;]*;\s*\}\s*return;\s*\}", tick)
    land = tick.find("hop_land(")
    need(g and re.search(r"uint32_t net_khz = fh_net_khz_at\(t, &ctr, &idx\);", tick[:g.start()]) and land > g.end(),
         "mode_dmr.inc.c fh_hop_tick(): a 0 kHz channel from fh_net_khz_at() is not refused before the landing (E-0A01, once\n"
         "        per dwell, then return) — a hop-set writer the rule missed lands the radio on rf_tune(0): E-0303 and a deaf dwell")
    rth = strip_comments(open(fwsrc.path("rtc_hop.inc.c")).read())
    need(re.search(r"\(idx < g_hopset_n && idx < 16u \? g_hopset\[idx\]\*1000u : 0u\)", body_of(rth, "hop_freq_hz") or ""),
         "rtc_hop.inc.c hop_freq_hz(): LIST mode reads g_hopset[idx] unbounded — an index from a stale N reads past the set")


def defines(code):
    return {m.group(1): int(m.group(2), 0)
            for m in re.finditer(r"^#define\s+(\w+)\s+(0x[0-9A-Fa-f]+|\d+)u?\s*$", code, re.M)}


def main():
    rf, bp, dmr = strip_comments(open(RF).read()), strip_comments(open(BP).read()), strip_comments(open(DMR).read())
    cf = strip_comments(open(CALF).read())
    d_rf, d_bp = defines(rf), defines(bp)
    d_rf.update(defines(cf))

    # ---- PART 1: the constants ------------------------------------------------------------------
    split = d_rf.get("RF_BAND_SPLIT_KHZ")
    need(split is not None,
         "rf.inc.c: RF_BAND_SPLIT_KHZ is not defined. It is the VHF/UHF divide -- the line where\n"
         "        cal_apc() changes to a different NAND calibration entirely.")

    need(re.search(r"cal_valid\(\)\s*\?\s*cf_apc\(g_calimg,\s*khz,\s*pl\)", body_of(rf, "cal_apc") or ""),
         "rf.inc.c: cal_apc() must be calfmt.h's cf_apc() on the loaded cal image (one implementation).")
    cal = body_of(cf, "cf_apc")
    if need(cal is not None, "calfmt.h: cf_apc() not found -- it is the authority for every number here."):
        # the branch must use the NAME, not a re-typed literal
        need(re.search(r"khz\s*>=\s*RF_BAND_SPLIT_KHZ\s*\)\s*\{\s*bo\s*=", cal) and not re.search(r"\b200000u?\b", cal),
             "cal_apc()'s band branch is not written in terms of RF_BAND_SPLIT_KHZ. With a bare literal\n"
             "        there, the hop guard and the calibration can diverge silently -- and they would\n"
             "        diverge in the direction of keying a PA on the wrong band's cal.")
        # the two windows, read straight out of cal_apc's own arithmetic
        got = {}
        anchors = re.findall(r"khz\s*-\s*(\d+)\s*;.*?idx\s*>\s*(\d+)u\s*\)\s*idx\s*=\s*\2u", cal, re.S)
        need(len(anchors) == 2,
             "cal_apc(): could not read the two per-band windows (anchor kHz + clamp index). The gate\n"
             "        must derive them, not be told them -- found %d." % len(anchors))
        if len(anchors) == 2:
            (uhf_lo, uhf_ix), (vhf_lo, vhf_ix) = anchors      # UHF branch is written first
            got["BP_UHF_LO"] = int(uhf_lo)
            got["BP_UHF_HI"] = int(uhf_lo) + int(uhf_ix) * 1000
            got["BP_VHF_LO"] = int(vhf_lo)
            got["BP_VHF_HI"] = int(vhf_lo) + int(vhf_ix) * 1000
            # CONTAINMENT, not equality: the plan must sit INSIDE the calibrated window. Stock's UHF APC table is 121
            #   entries (400-520 MHz) while its band limit for this variant is 400-480: a band narrower than the cal is
            #   normal; a band WIDER is the bug.
            for k, v in sorted(got.items()):
                bp = d_bp.get(k)
                ok = bp is not None and ((bp >= v) if k.endswith("_LO") else (bp <= v))
                need(ok,
                     "bandplan.inc.c %s = %s lies OUTSIDE cal_apc()'s own window (%s %d, anchor + clamp*1 MHz).\n"
                     "        Outside that window cal_apc returns the EDGE entry, so the plan would let\n"
                     "        an operator configure a hopset the calibration cannot describe."
                     % (k, bp, ">=" if k.endswith("_LO") else "<=", v))

    need(d_bp.get("BP_BAND_SPLIT") == split,
         "bandplan.inc.c BP_BAND_SPLIT = %s but rf.inc.c RF_BAND_SPLIT_KHZ = %s. These MUST be one\n"
         "        number: the plan refuses a straddling range on one, and the hop refuses a crossing\n"
         "        retune on the other." % (d_bp.get("BP_BAND_SPLIT"), split))

    # ---- PART 2: the hop -----------------------------------------------------------------------
    hop = body_of(rf, "rf_hop_fast")
    if need(hop is not None, "rf.inc.c: rf_hop_fast() not found -- it is the KEYED mid-call retune path."):
        # (a) the guard, and it must come FIRST
        mg = re.search(r"\(\s*khz\s*>=\s*RF_BAND_SPLIT_KHZ\s*\)\s*!=\s*"
                       r"\(\s*g_cur_khz\s*>=\s*RF_BAND_SPLIT_KHZ\s*\)", hop)
        need(mg,
             "rf_hop_fast() has no band-crossing guard. This path SKIPS the VCO cal, reg 0x05, reg\n"
             "        0x1F and the APC, so a VHF<->UHF hop lands unlocked, through the wrong filter and\n"
             "        front end, driving the PA at the other band's calibration. (#123, R1's failure class)")
        m_first_write = re.search(r"\bat1846_(write|read)\s*\(", hop)
        if mg and m_first_write:
            need(mg.start() < m_first_write.start(),
                 "the band guard runs AFTER the first AT1846S access. It must be the FIRST thing in\n"
                 "        rf_hop_fast(): a half-applied cross-band retune is worse than a refused one.")
        need(re.search(r"g_fh_bandrej\s*\+\+", hop),
             "a refused hop is not counted. A radio silently sitting out dwells while the schedule\n"
             "        moves looks exactly like a dead link -- `dmr2 stat` must be able to say which.")

        # (b) break-before-make, in the right ORDER
        m_drop  = re.search(r"dac0_apc\s*\(\s*0\s*\)", hop)
        m_assign= re.search(r"g_cur_khz\s*=\s*khz\s*;", hop)
        need(m_drop, "rf_hop_fast() does not drop the PA drive to 0 before retuning. The PA must not be\n"
                     "        driven while the synthesiser is being moved and re-latched (break-before-make,\n"
                     "        the discipline PE5/PE6 already use and stock's slot gate applies every 30 ms).")
        need(m_assign, "rf_hop_fast() no longer publishes g_cur_khz -- dac0_apc()'s own per-band clamp reads it.")
        if m_assign:
            after = hop[m_assign.end():]
            need(re.search(r"dac0_apc\s*\(", after),
                 "THE APC IS NEVER RE-APPLIED AFTER THE RETUNE. The PA keeps the code latched at\n"
                 "        key-down, for the band it was on THEN.")
            need(re.search(r"rf_apc_eff\s*\(\s*khz\s*\)", after),
                 "the post-hop APC is not derived from the NEW frequency via rf_apc_eff(khz). A cached\n"
                 "        or constant value defeats the point: the drive must follow the frequency.")
            need(re.search(r"g_slotgate_apc\s*=\s*a\s*;", after),
                 "the slot gate's cached APC is not updated. It re-applies its own copy on every\n"
                 "        RF_TIMING edge (~30 ms), so a stale copy overwrites the re-apply within a slot.\n"
                 "        (Inert today -- slotgate_arm has never run, #92 -- which is exactly why a\n"
                 "        person would not connect the two when #92 is fixed.)")
            # never radiate unlocked: the keyed re-apply is guarded by the lock verdict, and a miss OWES it
            need(re.search(r"if\s*\(\s*g_fh_hop_locked\s*\)\s*\{[^}]*?dac0_apc\s*\(\s*a\s*\)", after),
                 "rf_hop_fast() re-applies the drive without checking the hop LOCKED. A keyed hop that\n"
                 "        missed lock then radiates off-frequency until the watchdog's next poll (E-0305 on\n"
                 "        one radio at VHF, 2/5 two-band Between-overs runs).")
            need(re.search(r"g_hop_drive_owed\s*=\s*a\s*;", after),
                 "an unlocked keyed hop holds the drive off but does not OWE it -- nothing restores it, so\n"
                 "        the rest of the dwell goes out silent.")
        # the repay is ONE helper (pll_repay_owed) that the watchdog calls — both the quiet poll and the keyed repair's
        # relock wait — so the body checked is the helper's, and the watchdog must still call it.
        wd = body_of(rf, "pll_watchdog_poll")
        rp = body_of(rf, "pll_repay_owed")
        need(wd is not None and rp is not None and re.search(r"if\s*\(\s*rf_pll_locked\s*\(\s*\)\s*\)\s*\{[^}]*?if\s*\(\s*r30\s*&\s*0x0040u?\s*\)\s*\(void\)\s*pll_repay_owed\s*\(", wd)
             and re.search(r"uint8_t\s+a\s*=\s*g_hop_drive_owed\s*;.*?g_slotgate_apc\s*=\s*a\s*;", rp, re.S)
             # ... and the repay actually DRIVES (dac0_apc(a)), and both keyed repairs' relock waits repay
             and re.search(r"dac0_apc\s*\(\s*a\s*\)", rp)
             and len(re.findall(r"if\s*\(\s*rf_pll_locked\s*\(\s*\)\s*\)\s*\{\s*\(void\)\s*pll_repay_owed\s*\(\s*\)\s*;\s*break;", wd)) >= 2,
             "pll_watchdog_poll() never repays an owed drive: an over whose keyed hop missed lock stays\n"
             "        silent until the next dwell's hop, even after the PLL relocks.")
        if m_drop and m_assign:
            need(m_drop.start() < m_assign.start(),
                 "the drive is dropped AFTER g_cur_khz moves. Break-before-make means before the retune.")

    # ---- the caller must honour the refusal -----------------------------------------------------
    tick = body_of(dmr, "fh_hop_tick")
    if need(tick is not None, "mode_dmr.inc.c: fh_hop_tick() not found -- it is rf_hop_fast()'s only caller."):
        need(re.search(r"if\s*\(\s*!\s*rf_hop_fast\s*\(\s*khz\s*\)\s*\)\s*return\s*;", tick),
             "fh_hop_tick() ignores rf_hop_fast()'s return. A REFUSED hop would then be counted as a\n"
             "        hop and published as the live channel -- putting a frequency the radio is NOT on\n"
             "        onto the display and the trail. An operator would chase the link on the wrong one.")
        need(re.search(r"g_fh_lock_us\s*\+\s*g_fh_apc_us|g_fh_apc_us\s*\+\s*g_fh_lock_us", tick),
             "g_fh_us no longer excludes the APC break-before-make. It is documented to mean THE RETUNE\n"
             "        and has been tracked at ~121 us across every run; letting the drive writes leak in\n"
             "        silently redefines a number wearing the same name.")


    # THE REJECTION MUST BE VISIBLE WHEN EVERY HOP IS REFUSED. g_fh_hops counts SUCCESSFUL hops, so a plan spanning
    # both bands leaves it at 0 and suppresses any report guarded by it. Printing the band count inside `if(g_fh_hops)`
    # hides the one diagnostic that explains a dead-looking link exactly when it is needed.
    stat = strip_comments(open(DMR).read())
    m_rej = re.search(r"if\s*\(\s*g_fh_bandrej\s*\)\s*\{", stat)
    need(m_rej,
         "nothing reports g_fh_bandrej under its OWN condition. A radio refusing every hop shows no\n"
         "        hops and no reason — the counter exists precisely to prevent that, and guarding it on\n"
         "        g_fh_hops (which counts only SUCCESSFUL hops) makes it invisible in the one case that\n"
         "        matters.")
    m_hops = re.search(r"if\s*\(\s*g_fh_hops\s*\)\s*\{", stat)
    if m_rej and m_hops:
        need(m_rej.start() < m_hops.start(),
             "the g_fh_bandrej report sits inside or after the `if(g_fh_hops)` block. It must be\n"
             "        reachable when g_fh_hops is ZERO — that is the whole point of it.")

    # the worst-lock figure counts LOCKED hops only — a deadline expiry is a nolock, not a slow lock
    need(re.search(r"if\(locked && g_fh_lock_us > g_fh_lock_us_max\) g_fh_lock_us_max = g_fh_lock_us;", rf)
         and not re.search(r"(?<!locked && )g_fh_lock_us > g_fh_lock_us_max\) g_fh_lock_us_max", rf.replace("if(locked && g_fh_lock_us", "")),
         "rf.inc.c: lock_us(worst) takes a hop that TIMED OUT (FH_LOCK_US_MAX) as its worst lock — a nolock reported as a slow\n"
         "        lock")
    # mastership is initialised before bandplan_load's first early return (a blank/refused record would leave g_ms
    # all-zero: "radio 0 is master", and a handover to id 0 taken as ours), and its self id follows a DMR-ID change
    bps = strip_comments(open(BPS).read())
    bl = body_of(bps, "bandplan_load") or ""
    i_init = bl.find("ms_init(&g_ms, (uint16_t)rid_dmr_id(), 0u, 0u);")
    # ...on the BOOT path only: a runtime `plan load` with no / a refused record must not demote a master
    need(re.search(r"static void bandplan_load\(int boot\)", bps) and
         re.search(r"#ifndef BPS_FAULT_RUNTIME_DEMOTES[^\n]*\n\s*if\(boot == 1\)\s*#endif\s*ms_init\(&g_ms, \(uint16_t\)rid_dmr_id\(\), 0u, 0u\);", bps) and
         "bandplan_load(argc > 2 && streq(argv[2], \"stored\") ? 2 : 0);" in bps and "bandplan_load(1);" in strip_comments(open(fwsrc.path("main.c")).read()),
         "bandplan_store.inc.c: a runtime `plan load` re-inits mastership before its blank/refused returns — a live master is\n"
         "        demoted to term 0 while the console says 'RAM plan unchanged'")
    # ...and a runtime load never moves the term BACKWARDS (live term above the record's stands) ...by VERSION, keeping
    #   a newer live plan WHOLE (g_bp = save) and never re-initing mastership on an equal version; and `plan load` is
    #   refused while a pairing is undecided ...per CHANNEL: the reload is the selected channel's plan (bpc_select),
    #   compared by ITS version (the live one snapshotted first), and only an older live plan (or `stored`) restores
    #   mastership from the radio's record
    need(re.search(r"const bandplan_t live = g_bp; const uint16_t lt = g_bp_term, ls = g_bp_seq; const int hm = g_hop_mode;\s*"
                   r"\(void\)bpc_select\(g_bpc_slot, g_bpc_khz, g_bpc_hb\);\s*"
                   r"#ifndef BPS_FAULT_RUNTIME_TERM_BACK[^\n]*\n\s*if\(boot == 0\)\{\s*const uint32_t was = \(\(uint32_t\)lt << 16\) \| ls, "
                   r"stored = bp_version\(\);\s*if\(was > stored\)\{ k_mutex_lock\(&g_bus\); g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm; k_mutex_unlock\(&g_bus\);\s*g_bps_kept_live\+\+; return; \}\s*"
                   r"if\(was == stored\)\{[^}]*return; \}\s*\}\s*#endif\s*"
                   r"if\(have\) bps_ms_restore\(&f\);", bps)
         and re.search(r'if\(streq\(s, "load"\)\)\{\s*if\(g_pend\.pending\)\{ puts_\([^;]*;\s*return; \}', bps),
         "bandplan_store.inc.c: a runtime `plan load` moves mastership back to the stored (older) term — slaves refuse the\n"
         "        master's adverts as stale and its plan versions fail anti-rollback")
    i_ret = bl.find("return")
    need(i_init >= 0 and (i_ret < 0 or i_init < i_ret),
         "bandplan_store.inc.c: bandplan_load() can return before ms_init(&g_ms, ...) — a blank or refused plan record leaves\n"
         "        mastership all-zero (self 0, master 0)")
    need(re.search(r"static void bandplan_identity_follow\(void\)\{ ms_set_self\(&g_ms, \(uint16_t\)rid_dmr_id\(\)\); \}", bps),
         "bandplan_store.inc.c: mastership's self id does not follow a DMR-ID change")
    # a mastership RECLAIM cancels a grant still being aired (else: two masters)
    bpw = strip_comments(open(fwsrc.path("bandplan_wire.inc.c")).read())
    need(re.search(r"if \(ms_tick\(&g_ms, k_ticks\) == MS_ADVERTISE\) \{ g_bpw_reclaim\+\+; g_bpw_adv_due = 1u;\s*"
                   r"(?:#ifndef BPW_FAULT_GRANT_SURVIVES_RECLAIM[^\n]*\n\s*)?g_bpw_grant_due = 0u;", bpw),
         "bandplan_wire.inc.c: a mastership reclaim leaves g_bpw_grant_due set — the grant is still aired after this radio\n"
         "        took mastership back, and both radios assert master")
    # `plan save` tells a failed WRITE (stored plan lost) from a refusal (nothing written)
    need(re.search(r"const uint32_t sf0 = g_bps_savefail;", strip_comments(open(fwsrc.path("bandplan_store.inc.c")).read()))
         and re.search(r"if\(g_bps_savefail != sf0\)\{ puts_\(\"plan SAVE FAILED", strip_comments(open(fwsrc.path("bandplan_store.inc.c")).read())),
         "bandplan_store.inc.c: a `plan save` whose flash write did not read back reports \"REFUSED, nothing written\" — the stored\n"
         "        plan is already erased and the next boot uses the defaults")
    # every plan / hopset EDITOR is refused while a pairing is undecided
    bps4 = strip_comments(open(fwsrc.path("bandplan_store.inc.c")).read())
    rth4 = strip_comments(open(fwsrc.path("rtc_hop.inc.c")).read())
    _ed1 = re.search(r"\(streq\(s,\"add\"\) \|\| streq\(s,\"on\"\) \|\| streq\(s,\"off\"\) \|\| streq\(s,\"del\"\) \|\| streq\(s,\"clear\"\) \|\| streq\(s,\"force\"\) \|\|\s*"
                   r"streq\(s,\"grant\"\)\) && \(pair_pending\(\) \|\| pwz_active\(\)\)\)\{\s*puts_\([^;]*;\s*return;", bps4)
    _ed2 = re.search(r"\(streq\(s,\"range\"\) \|\| streq\(s,\"add\"\) \|\| streq\(s,\"clear\"\)\) && \(pair_pending\(\) \|\| pwz_active\(\)\)\)\{\s*puts_\([^;]*;\s*return;", rth4)
    # ...AHEAD of the handlers it guards (below them — they return — it would guard nothing)
    _h1 = bps4.find('if(streq(s, "load"))'); _h2 = rth4.find('} else if (streq(s,"add") && argc>2){')
    # `hop band live|overs` edits the plan too (its Band Change flag): refused the same way, before the edit
    _ed3 = re.search(r"if\(pair_pending\(\) \|\| pwz_active\(\)\)\{\s*puts_\(\"hop band: REFUSED[^;]*;\s*return;\s*\}\s*\(void\)plan_edit\(PLAN_ED_FLAGS", rth4)
    need(_ed3, "rtc_hop.inc.c: `hop band` edits the plan's Band Change while a pairing is undecided")
    need(_ed1 and _ed2 and _h1 > _ed1.start() and _h2 > _ed2.start(),
         "bandplan_store.inc.c / rtc_hop.inc.c: a plan or hopset edit is accepted while a pairing is undecided — the pairing's confirm\n"
         "        saves it under the handover's version (one version, two plans: an FH PLAN MISMATCH nothing resolves)")
    # a reload keeps the terms the net has heard (Take Master must land above them)
    need(re.search(r"const uint16_t heard0 = ms_term_seen\(&g_ms\);\s*ms_init\(&g_ms, [^;]*;\s*(?:#ifndef BPS_FAULT_RELOAD_FORGETS_HEARD[^\n]*\n\s*)?"
                   r"if \(heard0 > g_ms\.term_heard\) g_ms\.term_heard = heard0;", bps4),
         "bandplan_store.inc.c: `plan load stored` forgets the terms the net has heard — the next Take Master re-uses a version a peer "
         "already holds with a different plan")
    # A PLAN PER CHANNEL. The version two radios compare is the SELECTED CHANNEL's plan's (not mastership's term); a
    # save writes that channel's plan AND mastership (the radio's record — a save that skips it forgets a Take Master at
    # the next boot); a Take Master re-issues the selected plan under its new term at seq 0.
    need(re.search(r"static uint32_t bp_version\(void\)\{ return ms_version\(g_bp_term, g_bp_seq\); \}", bps4),
         "bandplan_store.inc.c: bp_version() is not the selected channel's (g_bp_term, g_bp_seq) — a channel's plan compared under\n"
         "        mastership's term out-ranks (or under-ranks) a peer's same edit after any channel change (Stage 1)")
    need(re.search(r"if\(!bpc_put\(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq\) \|\| !bps_write_ms\(g_ms\.term, g_ms\.is_master\)\)\{ g_bps_savefail\+\+; return 0; \}",
                   body_of(bps4, "bandplan_save") or ""),
         "bandplan_store.inc.c: bandplan_save() does not write BOTH the channel's plan and mastership — a Take Master / grant is\n"
         "        forgotten at the next boot, or the plan saved under a term the radio no longer holds (Stage 1)")
    need(re.search(r"if \(ms_force\(&g_ms\) != MS_BECAME_MASTER\) return 0;\s*g_bp_term = g_ms\.term;\s*g_bp_seq = 0u;",
                   body_of(bps4, "bp_force_master") or ""),
         "bandplan_store.inc.c: Take Master no longer re-issues the selected channel's plan under the new term at seq 0 — `plan force`\n"
         "        stops resolving a mismatch and a stale peer's plan out-ranks the new master's (Stage 1)")
    # a grant to this radio's own id is refused before anything airs
    need(re.search(r"if\(\(uint16_t\)to == g_ms\.self_id\)\{ puts_\([^;]*;\s*return; \}\s*if\(ms_grant\(", bps4),
         "bandplan_store.inc.c: `plan grant <own id>` airs a grant nobody answers and reclaims at term+2")
    # ...and the menu's Take Master (the same refusal on the operator's path, R-U1)
    sap5 = strip_comments(open(fwsrc.path("settings_apply.inc.c")).read())
    need(re.search(r"case ACT_PLAN_FORCE:\s*(?:#ifndef SETAP_FAULT_FORCE_WHILE_PAIRING[^\n]*\n\s*)?"
                   r"if \(pair_pending\(\) \|\| pwz_active\(\)\) return SETAP_BAD;\s*(?:#endif\s*)?if \(!bp_force_master\(\)\) return SETAP_BAD;", sap5),
         "settings_apply.inc.c: the menu's Take Master seizes mastership while a pairing is undecided — the console refuses it")
    # ...and ANY change of mastership: the grant airs only while it is the handover still promised
    need(re.search(r"(?:#ifndef BPW_FAULT_GRANT_SURVIVES_CHANGE[^\n]*\n\s*)?if \(g_bpw_grant_due && !\(g_ms\.ho_pending && g_ms\.ho_to == g_bpw_grant_to && "
                   r"\(uint16_t\)\(ms_term_seen\(&g_ms\) \+ 1u\) == g_bpw_grant_term\)\)\s*g_bpw_grant_due = 0u;\s*(?:#endif\s*)?if \(g_bpw_grant_due\) \{", bpw),   # the term SEEN
         "bandplan_wire.inc.c: a grant goes on airing after a `plan force` / push / step-down / load / undo changed mastership —\n"
         "        the successor adopts term+1 next to a forced master")
    # ...and the follower is CALLED from the identity chokepoint, before its call-wire early return
    cw = strip_comments(open(fwsrc.path("call_wire.inc.c")).read())
    cif = body_of(cw, "call_identity_follow") or ""
    i_f, i_r = cif.find("bandplan_identity_follow();"), cif.find("return")
    need(i_f >= 0 and (i_r < 0 or i_f < i_r),
         "call_wire.inc.c: call_identity_follow() does not call bandplan_identity_follow() before its first return — the\n"
         "        mastership self id stays the boot-time DMR ID after an ID change")

    # THE CHANNEL'S HOP BANDS reach every hopset question. The plan's walk takes a band mask (bandplan.inc.c bp_*_in);
    # rtc_hop's four hopset functions must pass the channel's selection (hop_sel). One of the four on the whole plan = a
    # radio whose slow schedule, burst picks or Between-overs walk disagree about the set. The selection is the
    # channel's OWN plan's bands (g_bp is the selected channel's): every band it has a range switched on in. A selection
    # narrower than that = a channel that silently skips part of its plan.
    rth6 = strip_comments(open(fwsrc.path("rtc_hop.inc.c")).read())
    bp6  = strip_comments(open(BP).read())     # (`bp` is reused as a number further up)
    need(re.search(r"^\s*return bp_bands_on\(\);\s*$", body_of(rth6, "hop_sel") or "", re.M),
         "rtc_hop.inc.c: hop_sel() is not bp_bands_on() — the channel's own plan's bands no longer decide the hopset (Stage 1)")
    need(re.search(r"g_hop_mode \? bp_total_in\(hop_sel\(\)\) : g_hopset_n", body_of(rth6, "hop_N") or ""),
         "rtc_hop.inc.c: hop_N() does not count the channel's selected bands (bp_total_in(hop_sel()))")
    need(re.search(r"g_hop_mode \? bp_freq_hz_in\(idx, hop_sel\(\)\)", body_of(rth6, "hop_freq_hz") or ""),
         "rtc_hop.inc.c: hop_freq_hz() does not walk the channel's selected bands — its index space and hop_N()'s disagree")
    need(re.search(r"bp_total_in\(hop_sel\(\) & \(1u << \(band & 1u\)\)\)", body_of(rth6, "hop_band_count") or "")
         and re.search(r"bp_freq_hz_in\(k, hop_sel\(\) & \(1u << \(band & 1u\)\)\)", body_of(rth6, "hop_band_khz") or ""),
         "rtc_hop.inc.c: hop_band_count()/hop_band_khz() do not narrow the channel's selection to the band — burst picks\n"
         "        and Between overs would see a band the channel does not hop")
    need(re.search(r"return bp_total_in\(BP_BANDS_ALL\);", body_of(bp6, "bp_total") or "")
         and re.search(r"return bp_freq_hz_in\(idx, BP_BANDS_ALL\);", body_of(bp6, "bp_freq_hz") or ""),
         "bandplan.inc.c: bp_total()/bp_freq_hz() are not the ONE masked walk on every band — a second walk to drift (P1)")

    # ...and a new CHANNEL under a running hop re-lands: its frequency picks the bands (Own), but the hop owns the tune,
    # so the one channel setter must invalidate the landing or the radio sits on the old band's channel — deaf to its
    # net — until the next 8 s dwell edge (seen moving from a UHF to a VHF burst-FH channel: still on 401.040 MHz).
    ch6 = strip_comments(open(fwsrc.path("channels.inc.c")).read())
    need(re.search(r"if\(!tune_now && g_mode != MODE_ANALOG && hop_N\(\)\)\{\s*(?:#ifndef CHAN_FAULT_FREQ_NO_RELAND[^\n]*\n\s*)?"
                   r"g_fh_last_ctr = 0xFFFFFFFFu;\s*(?:#endif\s*)?return 1;\s*\}", body_of(ch6, "radio_set_channel_khz") or ""),
         "channels.inc.c: radio_set_channel_khz() stores a new channel under a running hop without invalidating the landing —\n"
         "        a VHF channel selected from a UHF one stays on a UHF channel until the next dwell edge (re-land)")

    part3()

    if err:
        print("check_bandplan: %d PROBLEM(S)" % len(err))
        for e in err:
            print("  - %s" % e)
        return 1
    print("check_bandplan: OK (split %d kHz shared with cal_apc; VHF %d-%d / UHF %d-%d derived from its\n"
          "                own table; the keyed hop refuses a band crossing and re-applies the drive)"
          % (split, d_bp.get("BP_VHF_LO"), d_bp.get("BP_VHF_HI"), d_bp.get("BP_UHF_LO"), d_bp.get("BP_UHF_HI")))
    return 0


def selftest():
    """Fault injection. Every case leaves the firmware COMPILING and, on a same-band bench, BEHAVING —
    which is why only a machine catches them."""
    import gateproof
    return gateproof.prove(__file__, [
        # --- the guard ---
        ("the band-crossing guard removed", "rf.inc.c",
         "    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){",
         "    if(0){"),
        ("the guard moved AFTER the first register access", "rf.inc.c",
         ["    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){\n"
          "        g_fh_bandrej++;\n"
          "        return 0;                     /* stay on the current channel; g_cur_khz unchanged */\n"
          "    }\n",
          "    uint16_t r = at1846_read(0x30);                        /* keep the LIVE enables (tx_on included) */"],
         ["",
          "    uint16_t r = at1846_read(0x30);\n"
          "    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){ g_fh_bandrej++; return 0; }"]),
        ("a refused hop is not counted", "rf.inc.c",
         "        g_fh_bandrej++;\n", ""),
        # --- the drive ---
        ("the APC re-apply removed (THE defect this task is about)", "rf.inc.c",
         "            if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);\n", ""),
        ("the re-apply uses a cached value instead of the new frequency's cal", "rf.inc.c",
         "        uint8_t a = rf_apc_eff(khz);", "        uint8_t a = g_slotgate_apc;"),
        ("break-before-make dropped (the PA driven through the retune)", "rf.inc.c",
         "if(g_tx_active){ apc_was = 1; uint32_t a0 = DWT_CYCCNT; g_slotgate_apc = 0u; dac0_apc(0); apc_cyc += DWT_CYCCNT - a0; }",
         "if(g_tx_active){ apc_was = 1; }"),
        ("the slot gate's cached APC left stale", "rf.inc.c",
         "        g_slotgate_apc = a;\n", ""),
        ("the keyed re-apply no longer waits for lock", "rf.inc.c",
         "        if(g_fh_hop_locked){", "        if(1){"),
        ("an unlocked keyed hop does not owe its drive", "rf.inc.c",
         "g_hop_drive_owed = a; g_hop_keyed_held++;", "g_hop_keyed_held++;"),
        ("the watchdog never repays an owed drive", "rf.inc.c",
         "g_slotgate_apc = a; g_hop_drive_owed = 0u;", "g_hop_drive_owed = 0u;"),
        ("the repay stamps the slot gate but never drives", "rf.inc.c",
         "    if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);\n    __asm__ volatile(\"msr primask, %0\" :: \"r\"(pm) : \"memory\");\n    g_hop_drive_repaid++;",
         "    __asm__ volatile(\"msr primask, %0\" :: \"r\"(pm) : \"memory\");\n    g_hop_drive_repaid++;"),
        ("a keyed repair's relock wait no longer repays", "rf.inc.c",
         "if(rf_pll_locked()){ (void)pll_repay_owed(); break; } } }", "if(rf_pll_locked()){ break; } } }"),
        ("the watchdog's quiet poll no longer calls the repay", "rf.inc.c",
         "if(r30 & 0x0040u) (void)pll_repay_owed();", "if(r30 & 0x0040u) (void)0;"),
        ("the re-apply moved BEFORE g_cur_khz (new value, old band's ceiling)", "rf.inc.c",
         "    g_cur_khz = khz;\n", ""),
        ("a timed-out hop counted as the worst lock", "rf.inc.c",
         "if(locked && g_fh_lock_us > g_fh_lock_us_max)", "if(g_fh_lock_us > g_fh_lock_us_max)"),
        # --- mastership's init ---
        ("bandplan_load returns before initialising mastership", "bandplan_store.inc.c",
         "    ms_init(&g_ms, (uint16_t)rid_dmr_id(), 0u, 0u);\n", ""),
        ("a failed write reported as nothing written", "bandplan_store.inc.c",
         "            if(g_bps_savefail != sf0){ puts_(\"plan SAVE FAILED", "            if(0){ puts_(\"plan SAVE FAILED"),
        ("`plan force` while a pairing is undecided", "bandplan_store.inc.c",
         "streq(s,\"clear\") || streq(s,\"force\") ||", "streq(s,\"clear\") ||"),
        ("a reload forgets the heard terms", "bandplan_store.inc.c",
         "    if (heard0 > g_ms.term_heard) g_ms.term_heard = heard0;\n", ""),
        ("a grant to our own id", "bandplan_store.inc.c",
         "        if((uint16_t)to == g_ms.self_id){", "        if(0){"),
        ("the menu's Take Master while a pairing is undecided", "settings_apply.inc.c",
         "            if (pair_pending() || pwz_active()) return SETAP_BAD;\n", ""),
        ("the plan-editor refusal moved below the `load` handler", "bandplan_store.inc.c",
         ['    if((streq(s,"add") || streq(s,"on") || streq(s,"off") || streq(s,"del") || streq(s,"clear") || streq(s,"force") ||\n        streq(s,"grant")) && (pair_pending() || pwz_active())){\n        puts_("plan: REFUSED — a pairing is undecided (it finishes by itself, or `pair cancel`)\\n"); return;\n    }\n#endif\n', '    if(streq(s, "load")){'],   # the refusal (code only) out, then into the load branch
         ['#endif\n', '    if(streq(s, "load")){\n    if((streq(s,"add") || streq(s,"on") || streq(s,"off") || streq(s,"del") || streq(s,"clear") || streq(s,"force") ||\n        streq(s,"grant")) && (pair_pending() || pwz_active())){\n        puts_("plan: REFUSED — a pairing is undecided (it finishes by itself, or `pair cancel`)\\n"); return;\n    }\n']),
        ("`hop band` while a pairing is undecided", "rtc_hop.inc.c",
         "            if(pair_pending() || pwz_active()){ puts_(\"hop band: REFUSED", "            if(0){ puts_(\"hop band: REFUSED"),
        ("`hop range` while a pairing is undecided", "rtc_hop.inc.c",
         "if ((streq(s,\"range\") || streq(s,\"add\")", "if ((streq(s,\"add\")"),
        ("a grant keeps airing after mastership changed", "bandplan_wire.inc.c",
         "    if (g_bpw_grant_due && !(g_ms.ho_pending && g_ms.ho_to == g_bpw_grant_to && (uint16_t)(ms_term_seen(&g_ms) + 1u) == g_bpw_grant_term))\n        g_bpw_grant_due = 0u;\n", ""),
        ("the grant guard compares the HELD term (cancels every grant when heard > held)", "bandplan_wire.inc.c",
         "(uint16_t)(ms_term_seen(&g_ms) + 1u) == g_bpw_grant_term))", "(uint16_t)(g_ms.term + 1u) == g_bpw_grant_term))"),
        ("a reclaim keeps airing the grant", "bandplan_wire.inc.c",
         "                                                   g_bpw_grant_due = 0u;\n", ""),
        ("a runtime plan load rolls the term back", "bandplan_store.inc.c",
         "    if(boot == 0){\n        const uint32_t was", "    if(0){\n        const uint32_t was"),
        ("the teardown's revert keeps the newer live plan", "bandplan_store.inc.c",
         "    if(boot == 0){\n        const uint32_t was", "    if(boot != 1){\n        const uint32_t was"),
        ("the revert demotes like a boot", "bandplan_store.inc.c",
         "    if(boot == 1)\n#endif", "    if(boot)\n#endif"),
        ("a newer live plan takes the stored ranges", "bandplan_store.inc.c",
         "        if(was > stored){ k_mutex_lock(&g_bus); g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm; k_mutex_unlock(&g_bus);",
         "        if(was > stored){ k_mutex_lock(&g_bus); k_mutex_unlock(&g_bus);"),
        ("an equal version re-inits mastership", "bandplan_store.inc.c",
         "        if(was == stored){ g_bps_loaded++; return; }", ""),
        ("Stage 1 the runtime reload is not the selected channel's", "bandplan_store.inc.c",
         "    (void)bpc_select(g_bpc_slot, g_bpc_khz, g_bpc_hb);\n", ""),
        ("Stage 1 a save forgets mastership", "bandplan_store.inc.c",
         "    if(!bpc_put(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq) || !bps_write_ms(g_ms.term, g_ms.is_master)){",
         "    if(!bpc_put(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq)){"),
        ("Stage 1 the version reads mastership's term", "bandplan_store.inc.c",
         "return ms_version(g_bp_term, g_bp_seq); }", "return ms_version(g_ms.term, g_bp_seq); }"),
        ("Stage 1 Take Master keeps the plan's old term", "bandplan_store.inc.c",
         "    g_bp_term = g_ms.term;", ""),
        ("plan load during an undecided pairing", "bandplan_store.inc.c",
         "        if(g_pend.pending){ puts_(\"plan load: REFUSED", "        if(0){ puts_(\"plan load: REFUSED"),
        ("a runtime plan load demotes the master", "bandplan_store.inc.c",
         "    if(boot == 1)\n#endif", "#endif"),
        ("the identity chokepoint stops calling the mastership follower", "call_wire.inc.c",
         "    bandplan_identity_follow();\n    if (!g_call_ready) return;", "    if (!g_call_ready) return;"),
        ("the follower called only after the not-ready return", "call_wire.inc.c",
         "    bandplan_identity_follow();\n    if (!g_call_ready) return;", "    if (!g_call_ready) return;\n    bandplan_identity_follow();"),
        # --- the caller ---
        ("the caller ignores a refusal (reports a channel it is not on)", "mode_dmr.inc.c",
         "    if(!rf_hop_fast(khz)) return;", "    (void)rf_hop_fast(khz);"),
        ("the APC cost leaks into the hop-timing number", "mode_dmr.inc.c",
         "        uint32_t off = g_fh_lock_us + g_fh_apc_us;", "        uint32_t off = g_fh_lock_us;"),
        # --- the constants (the half bandplan.inc.c claimed for weeks) ---
        ("the two split constants diverge", "bandplan.inc.c",
         "#define BP_BAND_SPLIT 200000u", "#define BP_BAND_SPLIT 300000u"),
        ("a band window edited away from the calibration's reach", "bandplan.inc.c",
         "#define BP_VHF_HI 174000u", "#define BP_VHF_HI 180000u"),
        ("cf_apc's branch re-typed as a literal", "calfmt.h",
         "    if(khz>=RF_BAND_SPLIT_KHZ){ bo=0x02u+pl;", "    if(khz>=200000u){ bo=0x02u+pl;"),
        ("cal_apc no longer the shared formula", "rf.inc.c",
         "return cal_valid() ? cf_apc(g_calimg, khz, pl) : 0u;", "return cal_valid() ? cal_u8(0x02u + (uint32_t)pl) : 0u;"),
        ("the rejection report hidden behind the successful-hop count", "mode_dmr.inc.c",
         "    if(g_fh_bandrej){", "    if(g_fh_hops && g_fh_bandrej){"),
        # --- the channel's Hop Bands ---
        ("hop_N counts the whole plan", "rtc_hop.inc.c",
         "g_hop_mode ? bp_total_in(hop_sel()) : g_hopset_n", "g_hop_mode ? bp_total() : g_hopset_n"),
        ("hop_freq_hz walks the whole plan", "rtc_hop.inc.c",
         "g_hop_mode ? bp_freq_hz_in(idx, hop_sel())", "g_hop_mode ? bp_freq_hz(idx)"),
        ("hop_band_count ignores the selection", "rtc_hop.inc.c",
         "return bp_total_in(hop_sel() & (1u << (band & 1u)));", "return bp_total_in(1u << (band & 1u));"),
        ("Stage 1 hop_sel drops a band of the channel's own plan", "rtc_hop.inc.c",
         "    return bp_bands_on();\n}", "    return bp_bands_on() & 2u;\n}"),
        ("bp_total re-walks the ranges itself", "bandplan.inc.c",
         "static uint32_t bp_total(void){ return bp_total_in(BP_BANDS_ALL); }",
         "static uint32_t bp_total(void){ uint32_t t = 0, i; for(i = 0; i < g_bp.n; i++) if(g_bp.r[i].on) t += g_bp.r[i].count; return t; }"),
        ("a new channel under a running hop does not re-land", "channels.inc.c",
         "        g_fh_last_ctr = 0xFFFFFFFFu;\n#endif\n        return 1;", "#endif\n        return 1;"),
        # --- PART 3: the hop set changes only under g_bus (#179) ---
        ("#179 Send to Net installs the draft off the bus (the defect)", "plan_edit.inc.c",
         ["    k_mutex_lock(&g_bus);\n    g_bp = g_bp_draft.bp; g_bp_term = term;", "    plan_reland();\n    k_mutex_unlock(&g_bus);\n    if(bandplan_save()) return PLAN_SAVE_OK;"],
         ["    g_bp = g_bp_draft.bp; g_bp_term = term;", "    plan_reland();\n    if(bandplan_save()) return PLAN_SAVE_OK;"]),
        ("#179 the install's span closed before the install", "plan_edit.inc.c",
         ["    k_mutex_lock(&g_bus);\n    g_bp = g_bp_draft.bp; g_bp_term = term;", "    plan_reland();\n    k_mutex_unlock(&g_bus);\n    if(bandplan_save()) return PLAN_SAVE_OK;"],
         ["    k_mutex_lock(&g_bus); k_mutex_unlock(&g_bus);\n    g_bp = g_bp_draft.bp; g_bp_term = term;", "    plan_reland();\n    if(bandplan_save()) return PLAN_SAVE_OK;"]),
        ("#179 a live edit reaches &g_bp before the lock", "plan_edit.inc.c",
         "    k_mutex_lock(&g_bus);\n    const int e = plan_ed_apply(&g_bp, op, i, r);",
         "    const int e = plan_ed_apply(&g_bp, op, i, r);\n    k_mutex_lock(&g_bus);"),
        ("#179 a non-const pointer to g_bp stored (inside a span too)", "plan_edit.inc.c",
         "    k_mutex_lock(&g_bus);\n    const int e = plan_ed_apply(&g_bp, op, i, r);",
         "    k_mutex_lock(&g_bus);\n    bandplan_t *lp = &g_bp; (void)lp;\n    const int e = plan_ed_apply(&g_bp, op, i, r);"),
        ("#179 `plan local` off the bus", "plan_edit.inc.c",
         ["    k_mutex_lock(&g_bus);             /* the hop set changes under g_bus (#179) */\n", "    plan_reland();\n#endif\n    k_mutex_unlock(&g_bus);\n"],
         ["", "    plan_reland();\n#endif\n"]),
        ("#179 an adopted plan installed off the bus", "bandplan_wire.inc.c",
         ["        k_mutex_lock(&g_bus);\n        g_bp = cand;", "#endif\n        k_mutex_unlock(&g_bus);\n"],
         ["        g_bp = cand;", "#endif\n"]),
        ("#179 the pairing's undo off the bus", "bandplan_wire.inc.c",
         ["    k_mutex_lock(&g_bus);               /* the hop set changes under g_bus (#179): the undo runs off it (pair_decide) */\n",
          "    g_hop_mode = g_bpw_pair_snap.hop_mode;\n    k_mutex_unlock(&g_bus);\n"],
         ["", "    g_hop_mode = g_bpw_pair_snap.hop_mode;\n"]),
        ("#179 a channel select installs off the bus", "bandplan_chan.inc.c",
         ["    k_mutex_lock(&g_bus);\n    g_bp = c;", "    k_mutex_unlock(&g_bus);\n    return rc;"],
         ["    g_bp = c;", "    return rc;"]),
        ("#179 the menu's Freq Hop toggle off the bus", "rtc_hop.inc.c",
         ["    k_mutex_lock(&g_bus);            /* the hop set changes under g_bus (#179): the menu's toggle runs off it (settings_drain) */\n",
          "g_hop_mode = 1; g_hop_ctr = 0; }\n    k_mutex_unlock(&g_bus);\n"],
         ["", "g_hop_mode = 1; g_hop_ctr = 0; }\n"]),
        ("#179 a return from inside a span (the bus stays held)", "rtc_hop.inc.c",
         "    g_fh_enabled = on ? 1u : 0u;\n", "    g_fh_enabled = on ? 1u : 0u;\n    if(on > 1u) return;\n"),
        ("#179 an unlock without its lock", "rtc_hop.inc.c",
         "    k_mutex_lock(&g_bus);            /* the hop set changes under g_bus (#179): the menu's toggle runs off it (settings_drain) */\n", ""),
        ("#179 `hop range` calls bp_set_single outside the span", "rtc_hop.inc.c",
         "        k_mutex_lock(&g_bus);                                            /* the hop set changes under g_bus (#179) */\n        int e = bp_set_single(b, st, n);",
         "        int e = bp_set_single(b, st, n);\n        k_mutex_lock(&g_bus);"),
        ("#179 the boot's Freq Hop off the bus", "channels.inc.c",
         ["    k_mutex_lock(&g_bus);                            /* the hop set changes under g_bus (#179); a no-op before the kernel */\n",
          "    g_fh_enabled = (uint8_t)cs_fh_of(&r);            /* the channel's Freq Hop */\n    k_mutex_unlock(&g_bus);\n"],
         ["", "    g_fh_enabled = (uint8_t)cs_fh_of(&r);            /* the channel's Freq Hop */\n"]),
        ("#179 a runtime reload's keep-live restore off the bus", "bandplan_store.inc.c",
         "        if(was > stored){ k_mutex_lock(&g_bus); g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm; k_mutex_unlock(&g_bus);",
         "        if(was > stored){ g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm;"),
        ("#179 a CONST_READERS entry loses its const (a write waved through)", "bandplan.inc.c",
         "static int bp_check_of(const bandplan_t *p, uint32_t *which)", "static int bp_check_of(bandplan_t *p, uint32_t *which)"),
        ("#179 the dwell tick lands on 0 kHz (the reader guard removed)", "mode_dmr.inc.c",
         "    if(!net_khz){\n        if(g_fh_nochan_ctr != ctr){", "    if(0){\n        if(g_fh_nochan_ctr != ctr){"),
        ("#179 the reader guard after the landing decision (state already moved)", "mode_dmr.inc.c",
         ["    if(!net_khz){\n        if(g_fh_nochan_ctr != ctr){ g_fh_nochan_ctr = ctr; g_fh_nochan++; fault_note(E_FH_NOCHAN, (uint8_t)(idx >> 8), (uint8_t)idx, 0); }\n        return;\n    }\n",
          "    uint32_t khz = net_khz;\n"],
         ["", "    uint32_t khz = net_khz;\n    if(!net_khz){\n        if(g_fh_nochan_ctr != ctr){ g_fh_nochan_ctr = ctr; g_fh_nochan++; fault_note(E_FH_NOCHAN, (uint8_t)(idx >> 8), (uint8_t)idx, 0); }\n        return;\n    }\n"]),
        ("#179 hop_freq_hz reads g_hopset[] past N", "rtc_hop.inc.c",
         "(idx < g_hopset_n && idx < 16u ? g_hopset[idx]*1000u : 0u)", "(g_hopset[idx]*1000u)"),
        ("#179 a new hop-set writer with no span", "plan_edit.inc.c",
         "static int plan_draft_local(void)\n{", "static void plan_mode_off(void){ g_hop_mode = 0; }\nstatic int plan_draft_local(void)\n{"),
        # POSITIVE CONTROLS: a const read of the plan outside any span, and a write inside one, must pass.
        ("#179 a const read of g_bp outside a span (must still PASS)", "plan_edit.inc.c",
         "static int plan_draft_local(void)\n{", "static uint8_t plan_n_now(void){ const bandplan_t *q = &g_bp; return q->n; }\nstatic int plan_draft_local(void)\n{", False),
        ("#179 a new writer inside its own span (must still PASS)", "plan_edit.inc.c",
         "static int plan_draft_local(void)\n{", "static void plan_mode_off(void){ k_mutex_lock(&g_bus); g_hop_mode = 0; k_mutex_unlock(&g_bus); }\nstatic int plan_draft_local(void)\n{", False),
        # POSITIVE CONTROL: the gate must not simply notice edits.
        ("a comment reworded (must still PASS)", "rf.inc.c",
         "/* g_slotgate_armed + g_slotgate_last: declared beside g_slotgate_apc; rf_hop_fast reads them. */",
         "/* g_slotgate_armed + g_slotgate_last live beside g_slotgate_apc; rf_hop_fast reads them. */", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

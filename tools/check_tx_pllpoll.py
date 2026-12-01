#!/usr/bin/env python3
"""check_tx_pllpoll — EVERY live keyed TX loop polls the PLL, so a carrier-less over cannot be silent.

Without a PLL poll in the TX loop the firmware cannot tell whether its own transmitter is producing a carrier, and says
nothing when it is not. Measured with a spectrum analyser over 8 plain keys: one radiated NOTHING — 7.6 dB
peak-to-floor, against 68-70 dB for a real carrier — while the firmware reported `relayed=54` and raised no fault.
`relayed` counts AMBE frames handed to the SCT; it knows nothing about RF, so a transmitter that never keyed reports a
healthy over.

The poll must be wired into the loops that RUN. pll_watchdog_tx_tick() wired only into a diagnostic's loop polls nothing
on a real over (`rf pllwd` reads "polls from the TX loop = 0" after hundreds of keys), and the service-thread watchdog
cannot cover the product loops because dispatch() holds g_bus for the whole keyed command. That is R-U1 — the instrument
wired to the path measured, not the path that runs. check_slotgate_wiring.py enforces the analogous rule for the TDMA
slot gate; this is that rule for the PLL poll.

WHAT IT CHECKS: every function listed below as a LIVE keyed TX loop contains a pll_watchdog_tx_tick() call — and breaks
on `g_pa_tripped || !g_tx_active` and on `g_keydown_tripped`, so an interlock or cap that un-keys the PA also ends the
over. The list is explicit and each entry says which command reaches it, so adding a TX path costs a line and a
sentence — which is the point.

Prove it: check_tx_pllpoll.py --selftest
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
# function name -> (file, what reaches it).  A keyed loop absent from here is not exempt; it is undeclared.
LOOPS = {
    "dmr_drv_tx_sustain":      ("mode_dmr.inc.c", "`dmr2 tx` AND the front-panel PTT — the shipped path"),
    "fm_over_impl":            ("mode_fm.inc.c",  "the analog FM over — `hw atx` AND the front-panel PTT in analog mode"),
    # dtx_relay (dmr_tx.inc.c) and hw_dmr_tx_sctcommanded (`hw txsct`) are retired with their key-downs: every DMR over
    # is dmr_over -> dmr_drv_tx_sustain.
}
LOOP_HEAD = r"for\(;;\)\{"          # the product overs' keyed hold loop (one per function)
# the BENCH carrier holds key the PA too and hold g_bus for the whole key (the service's watchdog never runs under
# them): they must poll the PLL as well. They have their own (combined) trip breaks, checked by check_pa_interlock, so
# only the poll is required here.
BENCH_LOOPS = {
    "rf_tx_timed": ("rf.inc.c",      "`rf tx <khz> <apc> <secs>` — a bench carrier"),
    "cmd_hop":     ("rtc_hop.inc.c", "`hop tx` — a keyed hop sweep (the dwell loop)"),
}
# the call must sit INSIDE the keyed hold loop itself, not anywhere in the function (cmd_hop is the whole `hop`
# command): the loop head each one is found by.
BENCH_LOOP_HEAD = {
    "rf_tx_timed": r"for\(uint32_t ms=0; ms<secs\*1000u; ms\+\+\)\{",
    "cmd_hop":     r"for\(uint32_t d = 0; d < dwell; d\+\+\)\{",
}


_ARM_DEFS = {"__arm__"}          # the firmware build's own predefines; the Makefile adds only the BUILD_* stamp


def _pp_cond(expr, defs):
    """evaluate an `#if`/`#elif` condition as the FIRMWARE build sees it: `defined(X)` from the `#define`s seen so far
    (+ the compiler's own), integer literals in any base/suffix, ! && || and parentheses. Recognising only `#if 0` would
    read `#if (0)`, `#if 0x0`, `#if defined(MON_HOST_BUILD)` and every `#elif` as LIVE. A condition that cannot be
    evaluated refuses the gate (fail CLOSED) instead of guessing."""
    e = re.sub(r"\bdefined\s*\(\s*(\w+)\s*\)|\bdefined\s+(\w+)",
               lambda m: " 1 " if (m.group(1) or m.group(2)) in defs else " 0 ", expr)
    e = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\b", lambda m: " %d " % int(m.group(1), 0), e)
    e = e.replace("&&", " and ").replace("||", " or ")
    e = re.sub(r"!(?!=)", " not ", e)
    if re.search(r"[A-Za-z_]\w*", re.sub(r"\b(and|or|not)\b", "", e)) or re.search(r"[^\d\s()andortn=<>!]", e):
        raise SystemExit("check_tx_pllpoll: cannot evaluate `#if %s` — teach live_code() this condition" % expr.strip())
    return bool(eval(e, {"__builtins__": {}}, {}))


def live_code(t):
    """the text the compiler builds: comments removed (newlines kept), dead `#if` arms dropped, and the fault-injection
    macros resolved as UNDEFINED (an `#ifdef X` arm is dead, an `#ifndef X` arm is live) — so a call on its own line
    inside a block comment, under `#if 0`, or under an inverted `#ifdef ..._FAULT_...` does not read as a live poll.
    `#if`/`#elif` conditions are EVALUATED (_pp_cond); `#ifdef`/`#ifndef` follow the `#define`s seen."""
    t = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), t, flags=re.S)
    t = re.sub(r"//[^\n]*", "", t)
    out, stack, defs = [], [], set(_ARM_DEFS)   # stack of [this_arm_live, any_arm_taken, parent_live]
    for ln in t.split("\n"):
        d = ln.strip()
        live = all(x[0] for x in stack)
        m = re.match(r"#\s*(ifdef|ifndef|if|elif|else|endif|define|undef)\b\s*(.*)", d)
        if not m:
            out.append(ln if live else ""); continue
        kw, rest = m.group(1), m.group(2)
        if kw in ("define", "undef"):
            if live:
                name = re.match(r"(\w+)", rest)
                if name: (defs.add if kw == "define" else defs.discard)(name.group(1))
            out.append(ln if live else ""); continue
        if kw in ("ifdef", "ifndef", "if"):
            name = (re.match(r"(\w+)", rest) or [None, ""])[1] if kw != "if" else None
            arm = (name in defs) if kw == "ifdef" else (name not in defs) if kw == "ifndef" else (live and _pp_cond(rest, defs))
            stack.append([arm, arm]); out.append(""); continue
        if not stack:
            out.append(""); continue
        if kw == "elif":
            arm = (not stack[-1][1]) and (not live_parent(stack) or _pp_cond(rest, defs))
            stack[-1][0] = arm; stack[-1][1] = stack[-1][1] or arm
        elif kw == "else":
            stack[-1][0] = not stack[-1][1]; stack[-1][1] = True
        else:
            stack.pop()
        out.append("")
    return "\n".join(out)


def live_parent(stack):
    """True when every enclosing arm (all but the innermost) is live — a dead parent's `#elif` need not evaluate."""
    return all(x[0] for x in stack[:-1])


def loop_body(body, head_re):
    """The brace-matched body of the first loop whose head matches, or None."""
    m = re.search(head_re, body or "")
    if not m:
        return None
    i = m.end() - 1; d = 0
    for k in range(i, len(body)):
        if body[k] == "{": d += 1
        elif body[k] == "}":
            d -= 1
            if d == 0: return body[i:k + 1]
    return None
# Note: MATCH A STATEMENT, NOT A SUBSTRING. The function's own explanatory comment contains the text
# "pll_watchdog_tx_tick()", and a substring test cannot tell a CALL from a MENTION: an injection that deletes the
# comment and leaves the call would read a removable poll as present (R-C5). A gate that cannot tell code from prose is
# not checking code.
CALL_RE = re.compile(r"^[ \t]*pll_watchdog_tx_tick\s*\(\s*\)\s*;", re.M)
CALL = "pll_watchdog_tx_tick();"   # kept for the message text only
# the SAME loops must also END on the PA's own state. keydown_check (the key-down cap and the interlock) un-keys through
# rf_tx_off and does not stop the loop; a loop without the break keeps relaying into an un-keyed radio — in the walkie
# for as long as PTT is held. A break statement, not a mention.
PA_RE = re.compile(r"^[ \t]*if\s*\(\s*g_pa_tripped\s*\|\|\s*!g_tx_active\s*\)\s*\{[^}]*\bbreak\s*;", re.M)
KD_RE = re.compile(r"^[ \t]*if\s*\(\s*g_keydown_tripped\s*\)\s*\{[^}]*\bbreak\s*;", re.M)
# the DMR over also ENDS when the v3 IV space of the over is spent: otherwise the over keeps keying silence. Encrypted
# DMR only: the FM over carries no IV.
EX_RE = re.compile(r"^[ \t]*if\s*\(\s*c->enc\s*&&\s*g_vtx\.exhausted\s*\)\s*\{[^}]*\bbreak\s*;", re.M)
EX_LOOPS = ("dmr_drv_tx_sustain",)
# and on the opt-in TOT (`hw tot`, ships OFF): both product loops ask hw_tot_expired() after their key-down-cap break.
TOT_RE = re.compile(r"^[ \t]*if\s*\(\s*hw_tot_expired\s*\(\s*\)\s*\)\s*(?:break\s*;|\{[^}]*\bbreak\s*;)", re.M)   # braced: records g_rl_end


def guarded_at(text, pos):
    """THE ONE "is this statement conditional on its own text?" rule, shared by every gate that asks it (pllpoll top(),
    slotgate arms(), the nonce key, armed_honest, the terminator gate's crypto arm, fh_timing's sweep restore). The
    statement at `pos` is GUARDED when any non-blank text sits between it and the previous `;` `{` `}`: a same-line or
    previous-line `if(x)` / `else`, a `c ? a :` ternary, a `x &&`, a `for(...;...;...)` header. A bare goto label
    (`out:`) is not a guard. One rule, one set of mutants (separate previous-line regexes each miss the ternary). `text`
    should be live code (comments gone, literals blanked)."""
    k = pos - 1
    while k >= 0 and text[k] not in ";{}":
        k -= 1
    lead = text[k + 1:pos].strip()
    if not lead:
        return False
    return re.fullmatch(r"(?:[A-Za-z_]\w*\s*:\s*)+", lead) is None or bool(re.match(r"(?:case\b|default\s*:)", lead))



_LIT_RE = re.compile(r'"(?:\\(?:.|\n)|[^"\\\n])*"|\'(?:\\(?:.|\n)|[^\'\\\n])*\'')   # a backslash-newline continuation


def blank_literals(text):
    """string / char literals blanked IN PLACE (same length, so positions stay valid): a `"}"` or `')'` inside a literal
    would move the brace walk and the paren match (`if(g_never){ puts_("}"); x = 0; }` would read as unconditional). Not
    done inside live_code() — other rules match literal content (`streq(s,"tx")`)."""
    return _LIT_RE.sub(lambda q: q.group(0)[0] + " " * (len(q.group(0)) - 2) + q.group(0)[-1], text)


def _block_head(text, k):
    """the head of the block whose `{` is at k: ("cond", head) for if/while/for/switch/else/case, ("func", head) for a function
    (or macro) head, ("plain", head) for a bare scope, `do {`, or an initializer. A `for(;;)` header's own `;` are inside its
    parens, so it is matched by its balanced parens, not by a `[^;]` class (slotgate's old head regex missed it, B20-5)."""
    head = blank_literals(text[:k]).rstrip()
    if re.search(r"\belse$", head):
        return "cond", head
    if re.search(r"\bdo$", head):
        return "plain", head
    if head.endswith(")"):
        d, j = 0, len(head) - 1
        while j >= 0:
            if head[j] == ")": d += 1
            elif head[j] == "(":
                d -= 1
                if d == 0: break
            j -= 1
        m = re.search(r"([A-Za-z_]\w*)\s*$", head[:max(j, 0)])
        w = m.group(1) if m else ""
        if w in ("if", "while", "for", "switch"):
            return "cond", head   # the WHOLE head: an `else if(...)` must not read as a bare `if(...)` to `allow`
        return ("func" if w else "plain"), head
    if re.search(r"(?:\bcase\b[^;{}]*|\bdefault\s*):$", head):
        return "cond", head
    return "plain", head


def conditional_at(text, pos, allow=None):
    """guarded_at() PLUS every enclosing braced block up to the function head: a statement inside `if(g_never){ ... }`
    has nothing between it and its `{`, so guarded_at alone reads it as unconditional. `allow` is a regex for an
    enclosing condition that IS the rule (mon_set_mode's `if(m != MODE_DMR){`): that block is walked through, not
    counted. A plain scope and `do{ }while(0)` stay legal. Callers that judge a SPAN pass its text only: the walk stops
    where the text starts."""
    text = blank_literals(text)
    if guarded_at(text, pos):
        return True
    while True:
        d, k = 0, pos - 1
        while k >= 0:
            if text[k] == "}": d += 1
            elif text[k] == "{":
                if d == 0: break
                d -= 1
            k -= 1
        if k < 0:
            return False
        kind, head = _block_head(text, k)
        if kind == "func":
            # a function-like MACRO head inside a body (`IF_NEVER(1){ x = 0; }`) is not the function: a head with an
            #   unclosed `{` before it is a condition (judged by SHAPE — a declaration has a return type before its
            #   name — and, for a full file, by an unclosed `{`)
            line = " ".join(head.split("\n")[-2:])   # a return type on the line above the name is still a declaration
            decl = re.match(r"\s*[A-Za-z_][\w\s\*]*[\s\*]\**[A-Za-z_]\w*\s*\(", line) is not None
            return not decl or text[:k].count("{") - text[:k].count("}") > 0
        # the whole head: a 200-char slice could cut an `else` off
        if kind == "cond" and not (allow and re.search(allow, head)):
            return True
        pos = k


def top(rx, body):
    """the statement at the hold loop's OWN level, ahead of any `continue`: anywhere-in-the-loop would pass a poll moved
    inside `if(dlv && dn == 0){ }` (runs only on deliveries — a silent carrier is never polled), a trip break wrapped in
    `do { } while(0)` (breaks the inner loop only), and a break placed after `if(!dlv){ ...; continue; }`."""
    # string / char literals blanked before the brace count, and a statement whose previous line is a braceless guard
    #   (`if(x)` / `else` with no `{` or `;`) is not at loop level either: `if(g_cdstash_n)\n pll_watchdog_tx_tick();`
    #   polls only on deliveries
    body = blank_literals(body)   # the one literal blanker
    for m in rx.finditer(body):
        pre = body[:m.start()]
        if guarded_at(body, m.start() + len(m.group(0)) - len(m.group(0).lstrip())):   # the shared rule
            continue
        if pre.count("{") - pre.count("}") == 1 and not re.search(r"\bcontinue\s*;", pre):
            return m
    return None


def body_of(txt, fn):
    """Crude but sufficient: from the definition line to the next column-0 '}' that closes it."""
    m = re.search(r"^[a-z_].*\b%s\s*\(" % re.escape(fn), txt, re.M)   # [a-z_]: a definition may start with __attribute__
    if not m:
        return None
    start = m.start()
    end = txt.find("\n}\n", start)
    return txt[start:end if end != -1 else len(txt)]


def audit(src):
    bad = []
    for fn, (fname, reached_by) in sorted(LOOPS.items()):
        txt = src.get(fname)
        if txt is None:
            bad.append("%s: file missing" % fname); continue
        body = body_of(live_code(txt), fn)
        # every check reads the KEYED HOLD LOOP, not the whole function: a poll (or a trip break) hoisted to just before
        #   `for(;;){` runs once before the key and never during it — a silent carrier again
        if body is not None:
            body = loop_body(body, LOOP_HEAD)
            if body is None:
                bad.append("%s() (%s): its keyed hold loop `for(;;){` is gone — move LOOP_HEAD with it" % (fn, fname)); continue
        if body is None:
            bad.append("%s(): not found in %s — if the loop was renamed or retired, move this entry "
                       "with it rather than dropping the invariant." % (fn, fname))
        elif not top(CALL_RE, body):
            bad.append("%s() (%s) does NOT poll the PLL during the key (%s missing).\n"
                       "       Reached by: %s.\n"
                       "       A keyed loop without this cannot tell a transmitted over from a silent "
                       "one — measured: 7.6 dB on air, relayed=54, no fault."
                       % (fn, fname, CALL, reached_by))
        if body is not None and not top(PA_RE, body):
            bad.append("%s() (%s) does not end the over when the PA was un-keyed under it "
                       "(`if(g_pa_tripped || !g_tx_active){ ... break; }`)" % (fn, fname))
        if body is not None and not top(KD_RE, body):
            bad.append("%s() (%s) does not end the over on the key-down cap "
                       "(`if(g_keydown_tripped){ ... break; }`)" % (fn, fname))
        if body is not None and not top(TOT_RE, body):
            bad.append("%s() (%s) does not end the over on the opt-in TOT (`if(hw_tot_expired()) break;`)"
                       % (fn, fname))
        if body is not None and fn in EX_LOOPS and not top(EX_RE, body):
            bad.append("%s() (%s) does not end an encrypted over when its IV space is spent "
                       "(`if(c->enc && g_vtx.exhausted){ ... break; }`)" % (fn, fname))
    for fn, (fname, reached_by) in sorted(BENCH_LOOPS.items()):
        body = body_of(live_code(src.get(fname, "")), fn)
        lb = loop_body(body, BENCH_LOOP_HEAD[fn]) if body is not None else None
        if lb is None or not top(CALL_RE, lb):   # at the hold loop's own level (a braceless / dead-if poll must fail)
            bad.append("%s() (%s) does NOT poll the PLL during its keyed hold (%s missing) — reached by %s; a lost lock "
                       "radiates unlocked for the whole key and an owed drive is never repaid"
                       % (fn, fname, CALL, reached_by))
    return bad


def _src():
    out = {}
    for f in set(v[0] for v in list(LOOPS.values()) + list(BENCH_LOOPS.values())):
        p = fwsrc.path(f)
        if os.path.exists(p):
            out[f] = open(p, encoding="utf-8").read()
    return out


def selftest():
    # the "N/N caught" figure COUNTS the mutants as they report (a formula can print 37/37 while 41 ran). Every mutant
    #   line ends "-> CAUGHT"/"-> REFUSED" (a pass) or "!! MISSED !!"/"!! ACCEPTED !!" (a miss).
    import builtins
    _tally = [0, 0]
    def print(*a, **k):
        t = " ".join(str(x) for x in a)
        if re.search(r"-> (?:CAUGHT|REFUSED)\b", t): _tally[0] += 1; _tally[1] += 1
        elif "!! MISSED !!" in t or "!! ACCEPTED !!" in t: _tally[1] += 1
        builtins.print(*a, **k)
    src = _src()
    base = audit(src)
    if base:
        print("SELFTEST: the tree already fails:"); [print("   ", b) for b in base]; return 1
    ok = True
    for fn, (fname, _) in sorted(LOOPS.items()):
        m = dict(src)
        body = body_of(m[fname], fn)
        m[fname] = m[fname].replace(body, CALL_RE.sub("/* removed */", body, count=1), 1)
        hit = [b for b in audit(m) if b.startswith(fn + "(")]
        print("  poll removed from %-24s -> %s" % (fn, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
        for tag, rx in (("PA-trip break", PA_RE), ("key-down-cap break", KD_RE), ("TOT break", TOT_RE)):
            m = dict(src)
            body = body_of(m[fname], fn)
            m[fname] = m[fname].replace(body, rx.sub("/* removed */", body, count=1), 1)
            hit = [b for b in audit(m) if b.startswith(fn + "(")]
            print("  %s removed from %-14s -> %s" % (tag, fn, "CAUGHT" if hit else "!! MISSED !!"))
            ok = ok and bool(hit)
    for fn in EX_LOOPS:
        fname = LOOPS[fn][0]; m = dict(src)
        body = body_of(m[fname], fn)
        m[fname] = m[fname].replace(body, EX_RE.sub("/* removed */", body, count=1), 1)
        hit = [b for b in audit(m) if b.startswith(fn + "(")]
        print("  IV-exhausted break removed from %-10s -> %s" % (fn, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
    for fn, (fname, _) in sorted(BENCH_LOOPS.items()):
        m = dict(src)
        body = body_of(m[fname], fn)
        m[fname] = m[fname].replace(body, CALL_RE.sub("/* removed */", body, count=1), 1)
        hit = [b for b in audit(m) if b.startswith(fn + "(")]
        print("  poll removed from %-14s -> %s" % (fn, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
        # the poll behind a braceless / dead `if` inside the loop
        for tag, rep in (("braceless if", "if(g_never_set)\n                pll_watchdog_tx_tick();"),
                         ("dead if block", "if(d == 0xFFFFFFFFu){ pll_watchdog_tx_tick(); }")):
            m = dict(src); body = body_of(m[fname], fn)
            m[fname] = m[fname].replace(body, CALL_RE.sub(rep, body, count=1), 1)
            hit = [b for b in audit(m) if b.startswith(fn + "(")]
            print("  poll behind a %-14s in %-12s -> %s" % (tag, fn, "CAUGHT" if hit else "!! MISSED !!"))
            ok = ok and bool(hit)
        # the call MOVED out of the hold loop to just before it: still in the function, no longer per ms
        m = dict(src)
        body = body_of(m[fname], fn)
        lm = re.search(BENCH_LOOP_HEAD[fn], body)
        moved = CALL_RE.sub("", body, count=1)
        lm2 = re.search(BENCH_LOOP_HEAD[fn], moved)
        moved = moved[:lm2.start()] + "pll_watchdog_tx_tick();\n        " + moved[lm2.start():]
        m[fname] = m[fname].replace(body, moved, 1)
        hit = [b for b in audit(m) if b.startswith(fn + "(")]
        print("  poll moved out of %-14s's loop -> %s" % (fn, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
    # a poll that does not COMPILE: in a block comment, under #if 0, under an inverted fault #ifdef
    extra = 0
    for label, wrap in (("in a block comment", lambda c: "/*\n" + c + "\n*/"),
                        ("under #if 0",        lambda c: "#if 0\n" + c + "\n#endif"),
                        ("under #ifdef FAULT", lambda c: "#ifdef RFTX_FAULT_NO_WATCHDOG\n" + c + "\n#endif"),
                        # the conditions only an evaluator sees as dead
                        ("under #if (0)",      lambda c: "#if (0)\n" + c + "\n#endif"),
                        ("under #if 0x0",      lambda c: "#if 0x0\n" + c + "\n#endif"),
                        ("under #if host",     lambda c: "#if defined(MON_HOST_BUILD)\n" + c + "\n#endif"),
                        ("in a dead #elif",    lambda c: "#if 1\n#elif 1\n" + c + "\n#endif"),
                        ("in a taken #if's #else", lambda c: "#if !defined(MON_HOST_BUILD)\n#else\n" + c + "\n#endif")):
        m = dict(src)
        body = body_of(m["rf.inc.c"], "rf_tx_timed")
        call = CALL_RE.search(body)
        nb = body[:call.start()] + wrap(body[call.start():call.end()]) + body[call.end():]
        m["rf.inc.c"] = m["rf.inc.c"].replace(body, nb, 1)
        hit = [b2 for b2 in audit(m) if b2.startswith("rf_tx_timed(")]
        print("  rf_tx_timed's poll %-20s -> %s" % (label, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit); extra += 1
    # the poll / the PA break HOISTED to just before the keyed loop (once before the key, never during it)
    for fn, (fname, _) in sorted(LOOPS.items()):
        for what, rx in (("poll", CALL_RE), ("PA break", PA_RE)):
            m = dict(src)
            body = body_of(m[fname], fn)
            mm = rx.search(body)
            stmt = body[mm.start():mm.end()].strip()
            nb = body[:mm.start()] + body[mm.end():]
            lh = re.search(LOOP_HEAD, nb)
            nb = nb[:lh.start()] + stmt + "\n    " + nb[lh.start():]
            m[fname] = m[fname].replace(body, nb, 1)
            hit = [b2 for b2 in audit(m) if b2.startswith(fn + "(")]
            print("  %-20s %-8s hoisted before the loop -> %s" % (fn, what, "CAUGHT" if hit else "!! MISSED !!"))
            ok = ok and bool(hit); extra += 1
    # the statement buried below the loop's own level, or after a `continue`
    for fn, (fname, _) in sorted(LOOPS.items()):
        for what, rx, wrap in (("poll inside an if", CALL_RE, lambda st: "if(g_tx_active && 0){ " + st + " }"),
                               ("PA break in do/while", PA_RE, lambda st: "do { " + st + " } while(0);"),
                               ("PA break after continue", PA_RE, lambda st: "if(!g_tx_active){ wdt_kick(); continue; }\n        " + st)):
            m = dict(src)
            body = body_of(m[fname], fn)
            mm = rx.search(body)
            stmt = body[mm.start():mm.end()].strip()
            if "do {" in wrap("") and not stmt.rstrip().endswith("}"):
                # the PA regex stops at `break;` — take the closing brace of its block too
                end = body.find("}", mm.end()); stmt = body[mm.start():end + 1].strip(); mm_end = end + 1
            else:
                mm_end = mm.end()
            nb = body[:mm.start()] + "        " + wrap(stmt) + body[mm_end:]
            m[fname] = m[fname].replace(body, nb, 1)
            hit = [b2 for b2 in audit(m) if b2.startswith(fn + "(")]
            print("  %-20s %-24s -> %s" % (fn, what, "CAUGHT" if hit else "!! MISSED !!"))
            ok = ok and bool(hit); extra += 1
    # the poll / the PA break behind a BRACELESS guard on the previous line
    for fn, (fname, _) in sorted(LOOPS.items()):
        for what, rx in (("poll", CALL_RE), ("PA break", PA_RE)):
            m = dict(src)
            body = body_of(m[fname], fn)
            mm = rx.search(body)
            nb = body[:mm.start()] + "        if(g_dbg_never)\n" + body[mm.start():]
            m[fname] = m[fname].replace(body, nb, 1)
            hit = [b2 for b2 in audit(m) if b2.startswith(fn + "(")]
            print("  %-20s %-8s behind a braceless if -> %s" % (fn, what, "CAUGHT" if hit else "!! MISSED !!"))
            ok = ok and bool(hit); extra += 1
            # ...and behind a ternary continuation (the previous-line rule's blind spot)
            m = dict(src)
            nb = body[:mm.start()] + "        g_dbg_never ? (void)0 :\n" + body[mm.start():]
            m[fname] = m[fname].replace(body, nb, 1)
            hit = [b2 for b2 in audit(m) if b2.startswith(fn + "(")]
            print("  %-20s %-8s behind a ternary -> %s" % (fn, what, "CAUGHT" if hit else "!! MISSED !!"))
            ok = ok and bool(hit); extra += 1
    # a condition live_code cannot evaluate refuses (fail closed), never reads as live
    try:
        live_code("#if SOME_UNKNOWN_MACRO\nx\n#endif"); refused = False
    except SystemExit:
        refused = True
    print("  an unevaluable #if                -> %s" % ("REFUSED" if refused else "!! ACCEPTED !!"))
    ok = ok and refused; extra += 1
    m = dict(src)
    first = sorted(LOOPS)[0]
    m[LOOPS[first][0]] = m[LOOPS[first][0]].replace(first, first + "_renamed")
    print("  loop renamed away %-24s -> %s"
          % (first, "CAUGHT" if audit(m) else "!! MISSED !!"))
    ok = ok and bool(audit(m))
    ok = ok and _tally[0] == _tally[1] and _tally[1] > 0
    print("SELFTEST:", "%d/%d injected faults caught" % tuple(_tally) if ok else "FAILED (%d/%d caught)" % tuple(_tally))
    return 0 if ok else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = audit(_src())
    if bad:
        print("check_tx_pllpoll FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    print("TX PLL poll: all %d live keyed loop(s) poll the PLL through the key (it used to be "
          "wired ONLY to the `hw txsct` diagnostic, and `rf pllwd` read 0 polls on both radios)"
          % len(LOOPS))
    return 0


if __name__ == "__main__":
    sys.exit(main())

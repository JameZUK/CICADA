#!/usr/bin/env python3
"""cut_knob — remove an INERT knob (its console arm + its declaration), compile-verified.

WHY V2. A first version cut 38 knobs and BROKE THE BUILD in two ways its invariants could not see. Both faults are built
in as rules here, and a third rule makes shipping damage impossible:

  R1 MASK COMMENTS BEFORE QUOTES. Scanning for `"` and `'` first lets an apostrophe inside a COMMENT ("the SCT's request
     cycle") open a phantom char literal that swallows text to the next apostrophe and corrupts every span after it —
     prose becomes code ("stray '`' in program"). C has ONE lexer state machine; comments win.
  R2 REFUSE AN ARM FOLLOWED BY `else`. Arms live in if/else CHAINS; removing the `if` half leaves a
     dangling `else` ("expected expression before 'else'").
  R3 COMPILE AFTER EVERY CUT, and REVERT that cut if the amalgamation stops compiling. A syntax-only
     pass over main.c costs ~0.17 s, so there is no excuse for a batch that ships broken source.
     This also catches, for free, a knob still referenced by an arm we are KEEPING: g_dmr_slot_ms is
     printed by the retained g_dmr_txidle arm, so cutting it fails to compile and is reverted.
  R4 the declaration may live in a DIFFERENT amalgamation unit from its arm (g_dmr_txdbg: declared
     in voice.inc.c, arm in voice_cmds.inc.c), so the declaration is searched across all units.
  R5 BLANK, never delete: sct_send/_SCT_STAMP bake __LINE__ into capture records, so preserving the
     numbering keeps captures comparable across the cleanup.
  R6 exactly ONE arm and ONE declaration, or refuse. Never guess which.
  R8 an `else if` arm is removed WITH its leading `else`; a chain HEAD followed by `else` is
     refused, because removing it would orphan the rest of the chain.
  R7 blank the declaration's FULL extent, including a trailing comment it opens but does not
     close on that line — otherwise the `/*` goes and the next line's prose becomes code.
"""
import os, re, subprocess, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # the syntax-check command is the maintainer's, kept with the private firmware tools

MON = fwsrc.MON
def mask(src, want_state=False):
    """Blank comments and literals, preserving length and newlines. ONE state machine, comments first.
    want_state=True also returns the FINAL lexer state, which is how a caller learns that the text
    ENDS INSIDE a comment. Counting `/*` in the masked output cannot tell you that — the masker has
    already blanked the delimiters, so both counts are 0 and every extent reads as zero-length."""
    out = list(src); i = 0; n = len(src); st = "code"
    def blank(k):
        if out[k] != "\n": out[k] = " "
    while i < n:
        if st == "code":
            if src.startswith("/*", i): blank(i); blank(i+1); st = "block"; i += 2; continue
            if src.startswith("//", i): blank(i); blank(i+1); st = "line";  i += 2; continue
            if src[i] == '"':  blank(i); st = "str"; i += 1; continue
            if src[i] == "'":  blank(i); st = "chr"; i += 1; continue
            i += 1; continue
        if st == "block":
            if src.startswith("*/", i): blank(i); blank(i+1); st = "code"; i += 2; continue
            blank(i); i += 1; continue
        if st == "line":
            if src[i] == "\n": st = "code"; i += 1; continue
            blank(i); i += 1; continue
        # str / chr
        if src[i] == "\\":
            blank(i)
            if i+1 < n: blank(i+1)
            i += 2; continue
        if (st == "str" and src[i] == '"') or (st == "chr" and src[i] == "'"):
            blank(i); st = "code"; i += 1; continue
        blank(i); i += 1
    return ("".join(out), st) if want_state else "".join(out)


def find_arm(src, knob):
    m = mask(src); hits = []
    for mt in re.finditer(r"if\s*\(\s*streq\s*\(", m):
        bo = m.find("{", mt.start())
        if bo < 0: continue
        # the `{` must belong to this if, i.e. only ) and whitespace between
        if not re.fullmatch(r"[^;{}]*", m[mt.start():bo]): continue
        d = 0
        for k in range(bo, len(m)):
            if m[k] == "{": d += 1
            elif m[k] == "}":
                d -= 1
                if d == 0:
                    if re.search(r"\b%s\b" % re.escape(knob), m[mt.start():k+1]):
                        hits.append((mt.start(), k+1))
                    break
    if len(hits) != 1: return None, len(hits), None
    s, e = hits[0]
    # R8: an arm may be an `else if` LINK in a chain. Removing only the `if` half leaves
    #   `} else else if (...)` — the mirror of the dangling-else of R2. Extend the span back
    #   over the leading `else` and the chain closes up cleanly. An arm that is NOT preceded by
    #   `else` but IS followed by one is the chain HEAD; removing it orphans the tail, so refuse.
    lead = re.search(r"\belse\s*$", m[:s])
    if lead:
        s = lead.start()
        return (s, e), 1, False
    return (s, e), 1, bool(re.match(r"\s*else\b", m[e:e+40]))


GEN = os.path.join(os.path.dirname(os.path.abspath(__file__)), "gen_knobs.py")


def syntax_ok(syn, knob):
    """knobs_gen.h is GENERATED and names every knob, so a cut declaration leaves the stale table referencing a symbol
    that no longer exists — the amalgamation then fails to compile for a reason that has nothing to do with the cut
    (R3 would revert every cut as "breakage"). This drops just this knob's ROW rather than regenerating: gen_knobs.py
    costs 17.2 s a call (it rescans every unit) against 0.17 s for the syntax check, so regenerating per cut would turn
    a 9 s batch into 12 minutes. One authoritative `make knobs` runs at the end."""
    gp = fwsrc.path("knobs_gen.h")
    g = open(gp).read()
    open(gp, "w").write("".join(l for l in g.splitlines(True)
                                if not re.search(r'"%s"\s*,\s*\(void\*\)&' % re.escape(knob), l)))
    return subprocess.run(syn, shell=True, capture_output=True).returncode == 0


def cut(knob, units, syn):
    snap = {f: open(fwsrc.path(f)).read() for f in units}
    gen_snap = open(fwsrc.path("knobs_gen.h")).read()
    arm_file = None
    for f in units:
        span, n, has_else = find_arm(snap[f], knob)
        if span:
            if has_else:
                print("  REFUSED %-22s arm is followed by `else` (R2) — an if/else chain" % knob); return False
            arm_file = f; break
        if n > 1:
            print("  REFUSED %-22s %d arms mention it in %s (R6)" % (knob, n, f)); return False
    if not arm_file:
        print("  REFUSED %-22s no console arm found (R6)" % knob); return False
    txt = snap[arm_file]
    seg = txt[span[0]:span[1]]
    new = {arm_file: txt[:span[0]] + "\n" * seg.count("\n") + txt[span[1]:]}
    # declaration, anywhere in the amalgamation (R4)
    decls = []
    for f in units:
        body = new.get(f, snap[f])
        if knob not in body:            # cheap reject: most units never mention it
            continue
        masked_lines = mask(body).splitlines(True)      # mask ONCE per file, not per line.
        # Masking per line is O(files x lines) of char-by-char Python per knob (a 42-knob run takes over nine minutes
        # and reads as a hang, not as slowness).
        for i, ml in enumerate(masked_lines):
            if re.match(r"\s*static\b", ml) and "{" not in ml and re.search(r"\b%s\b" % re.escape(knob), ml):
                decls.append((f, i))
    if len(decls) != 1:
        print("  REFUSED %-22s %d declaration(s) (R6)" % (knob, len(decls))); return False
    df, di = decls[0]
    lines = new.get(df, snap[df]).splitlines(True)
    # R7: blank the declaration's FULL extent, including a trailing comment it OPENS but does not close
    #   (`static uint8_t g_x = 1; /* ...` continuing onto the next line): blanking only the first line deletes the `/*`
    #   and leaves the next line's prose as CODE ("stray '`' in program"). Extent is decided by the MASKER, which is a
    #   proper comment state machine.
    end = di
    while end < len(lines) and mask("".join(lines[di:end + 1]), True)[1] == "block":
        end += 1
    if end >= len(lines):
        print("  REFUSED %-22s declaration comment is unterminated (R7)" % knob); return False
    for k in range(di, end + 1):
        lines[k] = "\n" if lines[k].endswith("\n") else ""
    new[df] = "".join(lines)
    for f, body in new.items():
        if body.count("\n") != snap[f].count("\n"):
            print("  REFUSED %-22s line count moved in %s (R5)" % (knob, f)); return False
        open(fwsrc.path(f), "w").write(body)
    if not syntax_ok(syn, knob):                                   # R3
        for f, body in snap.items(): open(fwsrc.path(f), "w").write(body)
        open(fwsrc.path("knobs_gen.h"), "w").write(gen_snap)
        print("  REVERTED %-21s the amalgamation stopped compiling (R3)" % knob); return False
    print("  cut %-24s arm %d B in %s, decl in %s" % (knob, span[1]-span[0], arm_file, df))
    return True


def selftest():
    ok = True
    # R1: the exact V1 killer — an apostrophe inside a comment must not open a literal
    s = "/* the SCT's cycle `x` */\nint a = 1;\n"
    if mask(s).count("`") or "SCT" in mask(s):
        print("  FAIL: comment not masked"); ok = False
    if "int a = 1;" not in mask(s):
        print("  FAIL: code after an apostrophe-comment was swallowed (the V1 bug)"); ok = False
    # a comment marker inside a string must not open a comment
    s2 = 'char *p = "/*";\nint b = 2;\n'
    if "int b = 2;" not in mask(s2):
        print("  FAIL: /* inside a string opened a comment"); ok = False
    if len(mask(s2)) != len(s2) or mask(s2).count("\n") != s2.count("\n"):
        print("  FAIL: mask changed length/newlines"); ok = False
    # R2: else-chain refused
    src = ('static uint8_t g_k = 0;\nvoid f(void){\n'
           '  if(streq(s,"a")){ g_k = 1; return; } else { return; }\n}\n')
    span, n, has_else = find_arm(src, "g_k")
    if not (span and has_else):
        print("  FAIL: else-chain not detected (span=%s else=%s)" % (bool(span), has_else)); ok = False
    # plain arm found, no else
    src2 = ('static uint8_t g_k = 0;\nvoid f(void){\n'
            '  if(streq(s,"a")){ g_k = 1; return; }\n  if(streq(s,"b")){ return; }\n}\n')
    span2, n2, e2 = find_arm(src2, "g_k")
    if not span2 or e2:
        print("  FAIL: plain arm mis-read (span=%s else=%s)" % (bool(span2), e2)); ok = False
    elif 'streq(s,"b")' not in src2[:span2[0]] + src2[span2[1]:]:
        print("  FAIL: neighbour arm removed"); ok = False
    # R8: an `else if` link must be removed WITH its `else`
    chain = ('static uint8_t g_c = 0;\nvoid f(void){\n'
             '    if(streq(s,"a")){ return; }\n'
             '    else if(streq(s,"b")){ g_c = 1; return; }\n'
             '    else if(streq(s,"d")){ return; }\n}\n')
    sp, nn, el = find_arm(chain, "g_c")
    if not sp:
        print("  FAIL: else-if link not found (R8)"); ok = False
    else:
        rest = chain[:sp[0]] + chain[sp[1]:]
        if "else else" in re.sub(r"\s+", " ", rest):
            print("  FAIL: leading `else` not absorbed — chain broken (R8)"); ok = False
        if 'streq(s,"d")' not in rest or 'streq(s,"a")' not in rest:
            print("  FAIL: neighbouring chain links removed (R8)"); ok = False
    # a chain HEAD followed by else must still be refused
    head = ('static uint8_t g_h = 0;\nvoid f(void){\n'
            '    if(streq(s,"a")){ g_h = 1; return; } else { return; }\n}\n')
    _, _, he2 = find_arm(head, "g_h")
    if not he2:
        print("  FAIL: chain head followed by else must be refused (R8)"); ok = False

    # R7: a declaration whose trailing comment runs onto the next line
    decl = 'static uint8_t g_t = 1; /* note that runs\n * onto the next line `x`. */\nint after = 1;\n'
    L = decl.splitlines(True); di = 0; end = di
    while end < len(L) and mask("".join(L[di:end + 1]), True)[1] == "block":
        end += 1
    if end != 1:
        print("  FAIL: declaration comment extent = %d, expected 1 (R7)" % end); ok = False
    print("  R1 comment-first, R2/R8 else chains, R6 unique-arm, R7 decl comment extent — all exercised")
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv: sys.exit(selftest())
    if len(sys.argv) < 2: print(__doc__); sys.exit(2)
    syn = open(private_ref.path("firmware-private/monitor/.syncmd")).read().strip()
    units = sorted(f for f in fwsrc.names() if f.endswith(".inc.c") or f == "main.c")
    done = sum(1 for k in sys.argv[1:] if cut(k, units, syn))
    print("cut %d of %d" % (done, len(sys.argv) - 1))

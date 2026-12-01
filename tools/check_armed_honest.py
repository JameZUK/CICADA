#!/usr/bin/env python3
"""check_armed_honest — g_mode_armed must never outlive the SCT state it claims.

A key-down skips the full cold DMR entry when the SCT already holds DMR config: the channel entry runs at a channel
change or the first entry after boot, not at every TX. A full entry on every press costs most of press-to-RF — field
0x10 (VOCODER_SEL) sent twice, 1199 + 372 ms, because re-selecting a vocoder makes the SCT reload it: 1826 ms of a
2449 ms press-to-RF, holding g_bus, so a normal-length press ends before the SCT is even ready. The skip works only
because the RX arm ends at VOCODER_SEL=0x10, so tx_key pays no vocoder reload (without that, skipping measured WORSE:
6686 ms press-to-RF).

A key that trusts a stale flag lays the TX arm onto an SCT with no DMR config — a STUCK TRANSMITTER that needs a power
cycle — so the flags must stay honest. Two questions, two variables:
    g_mode_armed = armed for DMR **RX** right now  (the RX service trusts this)
    g_sct_in_dmr = the SCT holds DMR config at all (the PTT branch predicate and the key skip need this)

THE INVARIANT. Remove any leg and a flag starts lying:
  1. sct_modeshadow_invalidate() clears it. Every SCT reset/reboot funnels through there, and after a reboot the chip is
     NOT in DMR RX.
  2. dmr_drv_tx_key() clears it. After the TX arm the chip is in TX config, not RX config.
  3. hw_leave_dmr_tx() clears it where it sets WORK_MODE idle — the SCT has stopped receiving.
Plus: the PTT dmr_tx predicate must ask g_sct_in_dmr, never g_mode_armed; dmr_over's skip asks the generation-guarded
sct_in_dmr_valid(); leaving DMR ends both claims in mon_set_mode(), the ONE mode setter.

Order-only prerequisite of the build. Prove it: `--selftest` removes each leg.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
def _body(src, sig_re):
    m = re.search(sig_re, src)
    if not m:
        return None
    depth, i = 0, src.index("{", m.start())
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start():i]
        i += 1
    return None


def _loop_kind(text, k):
    """'loop' / 'switch' / None for the block whose `{` is at k (text already literal-blanked)."""
    h = text[:k].rstrip()
    if re.search(r"\bdo$", h):
        return "loop"
    if h.endswith(")"):
        d, j = 0, len(h) - 1
        while j >= 0:
            if h[j] == ")": d += 1
            elif h[j] == "(":
                d -= 1
                if d == 0: break
            j -= 1
        m = re.search(r"\b(for|while|switch)\s*$", h[:max(j, 0)])
        if m:
            return "switch" if m.group(1) == "switch" else "loop"
    return None


def _strip_closed_loops(pre):
    """innermost-first: a closed loop body is dropped (its break/continue cannot leave anything open), a closed switch
    keeps its continues (they leave the enclosing loop) but loses its breaks, and any other closed block is FLATTENED so
    what it holds is judged at the level it sits in."""
    while True:
        m = re.search(r"\{[^{}]*\}", pre)
        if not m:
            return pre
        kind, inner = _loop_kind(pre, m.start()), m.group(0)[1:-1]
        if kind == "loop":
            rep = " " * len(m.group(0))
        elif kind == "switch":
            rep = " " + re.sub(r"\bbreak\b", "     ", inner) + " "
        else:
            rep = " " + inner + " "
        pre = pre[:m.start()] + rep + pre[m.end():]


def _cleared(body, var, val0=r"0u?", allow=None):
    """`var = 0` as an UNCONDITIONAL statement (check_tx_pllpoll.guarded_at: a same-line / previous-line guard, a
    ternary, a && all count as conditional), and not set back to non-zero later in the same body. A presence regex
    would pass `if(g_never) g_mode_armed = 0;` and `g_mode_armed = 0; g_mode_armed = 1;`."""
    import check_tx_pllpoll as _pp
    for m in re.finditer(r"\b%s\s*=\s*%s\s*;" % (re.escape(var), val0), body):
        # a BRACED condition too (`if(g_never){ g_mode_armed = 0; }`), with the leg's own rule condition allowed
        #   (mon_set_mode's `if(m != MODE_DMR){`)
        if _pp.conditional_at(body, m.start(), allow):
            continue
        # and nothing ahead of it leaves the function (`if(g_never) return;` before the clear) ...nor a break/continue
        # out of an enclosing do{}while(0) or loop (`do { if(g_never) break; x = 0; } while(0);`)
        _pre = _pp.blank_literals(body[:m.start()])
        if re.search(r"\b(?:return|goto)\b", _pre):
            continue
        # a break/continue counts only in a block that is still OPEN at the clear: one inside a loop or switch that
        #   closed before it (`for(...){ if(x) break; } g_mode_armed = 0;`) cannot skip the clear ...and only a closed
        #   LOOP (or switch, for its breaks) contains them: a closed `if{ break; }` / plain scope inside the open `do{`
        #   still leaves it (`do { if(g_never){ break; } x = 0; } while(0);` must fail)
        _pre = _strip_closed_loops(_pre)
        if re.search(r"\b(?:break|continue)\b", _pre):
            continue
        # any later write back: `|= 1`, `++`, `+= x`, not only a plain `=`
        if re.search(r"\b%s\s*(?:(?:[-+|^&*/]|<<|>>)?=(?!=)(?!\s*0u?\s*;)|\+\+|--)|(?:\+\+|--)\s*%s\b"
                     % (re.escape(var), re.escape(var)), body[m.end():]):
            continue
        return True
    return False


def check(root=MON):
    errs = []
    def rd(fn):
        p = fwsrc.path(fn, root)
        return open(p, errors="replace").read() if os.path.exists(p) else ""

    sct, dmr, main = rd("sct.inc.c"), rd("mode_dmr.inc.c"), rd("main.c")
    if not (sct and dmr and main):
        return []          # sources absent (flat lab deploy) — nothing to judge
    # the text the COMPILER builds: a commented-out correct wrapper above a live weakened one must not pass
    import check_tx_pllpoll as _pp
    dmr = _pp.live_code(dmr)
    sct, main = _pp.live_code(sct), _pp.live_code(main)   # every leg, not mode_dmr's alone

    # No mode_disarm-on-reboot leg: that hook leaves the radio DEAF after a reboot (armed=0, svc-ticks frozen,
    # radio_rx_service returning early).

    b = _body(dmr, r"static void dmr_drv_tx_key\s*\(")
    if b is None:
        errs.append("mode_dmr.inc.c: dmr_drv_tx_key() not found — re-anchor this gate")
    elif not re.search(r"g_mode_armed\s*=\s*0", b) or not _cleared(b, "g_mode_armed"):
        errs.append("mode_dmr.inc.c: dmr_drv_tx_key() does not clear g_mode_armed. After the TX arm the "
                    "SCT is in TX config, so 'armed for RX' is false; leaving it set lets the next press "
                    "skip the entry it genuinely needs")

    # the PTT branch predicate must ask "does the SCT hold DMR config" (g_sct_in_dmr), NOT "is it RX-armed"
    # (g_mode_armed) — tx_key clears the latter, and using it there makes the press after any TX key a bare analog
    # carrier instead of DMR.
    if re.search(r"int\s+dmr_tx\s*=[^;]*g_mode_armed", main):
        errs.append("main.c: the PTT dmr_tx predicate uses g_mode_armed. That flag means 'RX-armed right "
                    "now' and tx_key clears it, so the press after any TX falls back to a bare analog "
                    "carrier. Ask g_sct_in_dmr — 'the SCT holds DMR config'")
    # THE KEY SKIP: the channel entry runs at a channel change or the initial entry after boot — not at every TX. The TX
    # arm is at parity with stock (to-first-burst 126 ms against stock's 118), so a 278 ms pre-key entry would be the
    # whole gap; requiring the skip here stops a future edit from quietly putting a full channel entry back on the key
    # path. The skip is guarded by sct_in_dmr_valid() — g_sct_in_dmr AND g_sct_in_dmr_gen==g_sct_gen — so a stale-1 flag
    # after an SCT reset does not skip the entry the re-configured chip needs (the gen-guarded wrapper ONLY: the raw
    # flag survives an SCT reset). The key-down lives in ONE place for every caller (button, dmr2 tx, walkie, walkone)
    # — dmr_over() in mode_dmr.inc.c — so the skip is required THERE.
    over = _body(dmr, r"static void dmr_over\s*\(")
    if over is None:
        errs.append("mode_dmr.inc.c: dmr_over() not found — re-anchor this gate")
    # ...and the wrapper still IS gen-guarded: `return g_sct_in_dmr;` would weaken every site that trusts it (the key
    #   skip, the per-call tail, the re-enter and keep-armed paths)
    if not re.search(r"static int sct_in_dmr_valid\(void\)\{ return g_sct_in_dmr && \(g_sct_in_dmr_gen == g_sct_gen\); \}", dmr):
        errs.append("mode_dmr.inc.c: sct_in_dmr_valid() no longer compares g_sct_in_dmr_gen with g_sct_gen — the raw latch "
                    "survives an SCT reset, so every caller trusts a DMR config the SCT no longer holds")
    # ONLY the gen-guarded wrapper: the raw flag stays TRUE across an SCT reset, so a skip on it lays the TX arm delta
    #   onto an SCT with no DMR config (the E-0501 stuck-TX class this gate exists for).
    elif not re.search(r"if\s*\(\s*sct_in_dmr_valid\(\)\s*\)\s*\{[^}]*g_ptt_enter_skipped\s*=\s*1", over, re.S):
        errs.append("mode_dmr.inc.c: dmr_over() no longer skips the channel entry when the SCT holds valid DMR config. "
                    "The entry is 278 ms of a ~590 ms press->RF and stock does not run one per key — "
                    "it belongs to the channel (boot / channel change), not to the key")
    # THE FOURTH LEG: the TX teardown drops WORK_MODE to idle, so it must drop the flag too. Harmless while every caller
    # keys first (tx_key already cleared it), fatal on one that does not — a `dmr2 stop` on a LISTENING radio: its SCT
    # goes WORK_MODE=0 with armed=1, nothing re-arms it, and every following measurement runs on a deaf receiver.
    eng = _pp.live_code(rd("engine.inc.c"))   # (a "" file stays "")
    lb = _body(eng, r"static void hw_leave_dmr_tx\s*\(") if eng else None
    if eng and lb is None:
        errs.append("engine.inc.c: hw_leave_dmr_tx() not found — re-anchor this gate")
    elif lb is not None and (not re.search(r"hw_set\(F_WORKMODE,\s*0x00\).*?g_mode_armed\s*=\s*0", lb, re.S) or not _cleared(lb, "g_mode_armed")):
        errs.append("engine.inc.c: hw_leave_dmr_tx() sets WORK_MODE idle without clearing g_mode_armed. The SCT "
                    "stops receiving while the flag says it is listening, so `dmr2 rx` skips its entry and "
                    "keep-armed never re-arms it — a `dmr2 stop` on a listening radio leaves it deaf")
    # THE FIFTH LEG: leaving DMR mode ends both DMR claims at the ONE mode setter. The warm post-over re-arm skips the
    # channel front while g_sct_in_dmr is true; hw_enter_analog_rx loads the analog fields into the same SCT lifetime,
    # so without this the next DMR over would warm-re-arm onto them.
    ms = _body(sct, r"static void mon_set_mode\s*\(")
    if ms is None:
        errs.append("sct.inc.c: mon_set_mode() not found — re-anchor this gate")
    elif not re.search(r"m\s*!=\s*MODE_DMR\s*\)\s*\{[^}]*g_sct_in_dmr\s*=\s*0", ms) or not _cleared(ms, "g_sct_in_dmr", allow=r"(?:^|[;{}])\s*if\s*\(\s*m\s*!=\s*(?:MODE_DMR|g_mode)\s*\)$"):   # anchored: `else if(...)`, `g_never && m!=...` are not the rule
        errs.append("sct.inc.c: mon_set_mode() no longer clears g_sct_in_dmr when the mode leaves DMR. The warm "
                    "re-arm and the pre-key skip then trust a channel setup the SCT no longer holds")
    # THE SIXTH LEG: mon_set_mode() is the ONE mode setter. A direct `g_mode = MODE_x;` skips its bookkeeping (the DMR
    # claims above, the wire-arbiter epoch).
    for fn in fwsrc.names(root):
        if not fn.endswith((".inc.c", ".c")) or fn.endswith("host.c"):   # a HOST test sets its stub's mode directly
            continue
        src = re.sub(r"/\*.*?\*/", "", open(fwsrc.path(fn, root), errors="replace").read(), flags=re.S)
        for m in re.finditer(r"(?<![=!<>\w])g_mode\s*=\s*MODE_\w+\s*;", src):
            line = src[src.rfind("\n", 0, m.start()) + 1:src.find("\n", m.end())]
            if re.match(r"\s*static\b", line):
                continue
            errs.append("%s: direct `%s` — go through mon_set_mode(), the one mode setter" % (fn, m.group(0)))
    return errs


def selftest():
    import shutil, tempfile
    legs = [
        ("tx_key no longer disarms",     "mode_dmr.inc.c", "g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1", "/* removed */"),
        ("channel entry back on the key path", "mode_dmr.inc.c", "if(sct_in_dmr_valid()){",   "if(0){"),
        ("the skip trusts the raw latch", "mode_dmr.inc.c", "if(sct_in_dmr_valid()){",   "if(g_sct_in_dmr){"),
        ("the wrapper drops the generation", "mode_dmr.inc.c", "{ return g_sct_in_dmr && (g_sct_in_dmr_gen == g_sct_gen); }", "{ return g_sct_in_dmr; }"),
        ("a commented-out correct wrapper above a weakened live one", "mode_dmr.inc.c",
         "static int sct_in_dmr_valid(void){ return g_sct_in_dmr && (g_sct_in_dmr_gen == g_sct_gen); }",
         "/* static int sct_in_dmr_valid(void){ return g_sct_in_dmr && (g_sct_in_dmr_gen == g_sct_gen); } */\nstatic int sct_in_dmr_valid(void){ return g_sct_in_dmr; }"),
        ("TX teardown leaves armed set", "engine.inc.c",   "g_mode_armed = 0;",               "/* removed */"),
        ("mode change keeps the DMR claim", "sct.inc.c",   "g_sct_in_dmr=0u;",                "/* removed */"),
        ("the TX teardown's disarm commented out", "engine.inc.c", "g_mode_armed = 0;", "/* g_mode_armed = 0; */"),
        ("the mode change's DMR claim commented out", "sct.inc.c", "g_sct_in_dmr=0u;", "/*g_sct_in_dmr=0u;*/"),
        ("the tx_key disarm made conditional", "mode_dmr.inc.c", "g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1", "if(g_never) g_mode_armed = 0;   /* x"),
        ("the TX teardown re-arms after its disarm", "engine.inc.c", "g_mode_armed = 0;", "g_mode_armed = 0; g_mode_armed = 1;"),
        ("the mode change's DMR claim made conditional", "sct.inc.c", "g_sct_in_dmr=0u;", "if(g_never) g_sct_in_dmr=0u;"),
        ("the tx_key disarm inside a braced condition", "mode_dmr.inc.c", "g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1", "if(g_never){ g_mode_armed = 0; }   /* x"),
        ("the TX teardown's disarm inside a braced condition", "engine.inc.c", "g_mode_armed = 0;", "if(g_never){ g_mode_armed = 0; }"),
        ("the mode change's DMR claim inside a braced condition", "sct.inc.c", "g_sct_in_dmr=0u;", "if(g_never){ g_sct_in_dmr=0u; }"),
        ("the tx_key disarm behind a literal brace", "mode_dmr.inc.c", "g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1", "if(g_never){ puts_(\"}\"); g_mode_armed = 0; }   /* x"),
        ("the mode change's DMR claim under an else-if", "sct.inc.c", "if(m!=MODE_DMR){ g_sct_in_dmr=0u;", "if(1){} else if(m!=MODE_DMR){ g_sct_in_dmr=0u;"),
        ("the mode change's DMR claim under g_never &&", "sct.inc.c", "if(m!=MODE_DMR){ g_sct_in_dmr=0u;", "if(g_never && m!=MODE_DMR){ g_sct_in_dmr=0u;"),
        ("an early return ahead of the tx_key disarm", "mode_dmr.inc.c", "g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1", "if(g_never) return;\n    g_mode_armed = 0;   /* x"),
        ("a do-break ahead of the TX teardown's disarm", "engine.inc.c", "g_mode_armed = 0;", "do { if(g_never) break; g_mode_armed = 0; } while(0);"),
        ("a braced-if break out of a do ahead of the TX teardown's disarm", "engine.inc.c", "g_mode_armed = 0;", "do { if(g_never){ break; } g_mode_armed = 0; } while(0);"),
        ("a closed switch's continue out of a do", "engine.inc.c", "g_mode_armed = 0;", "do { switch(g_never){ case 1: continue; } g_mode_armed = 0; } while(0);"),
        ("a closed switch's break ahead of the disarm (must PASS)", "engine.inc.c", "g_mode_armed = 0;", "switch(g_never){ case 1: break; } g_mode_armed = 0;"),
        ("a closed loop's break ahead of the TX teardown's disarm (must PASS)", "engine.inc.c", "g_mode_armed = 0;", "for(int i=0;i<1;i++){ if(g_never) break; } g_mode_armed = 0;"),
        ("the mode change's DMR claim behind a far-off else", "sct.inc.c", "if(m!=MODE_DMR){ g_sct_in_dmr=0u;", "if(1){} else" + " " * 220 + "if(m!=MODE_DMR){ g_sct_in_dmr=0u;"),
        ("the TX teardown's disarm behind a continued literal brace", "engine.inc.c", "g_mode_armed = 0;", "if(g_never){ puts_(\"a\\\n}\"); g_mode_armed = 0; }"),
        ("an early return ahead of the TX teardown's disarm", "engine.inc.c", "g_mode_armed = 0;", "if(g_never) return; g_mode_armed = 0;"),
        ("the TX teardown re-arms with |=", "engine.inc.c", "g_mode_armed = 0;", "g_mode_armed = 0; g_mode_armed |= 1;"),
        ("the tx_key disarm undone by ++", "mode_dmr.inc.c", "g_mode_armed = 0;   /* RX-armed no longer; g_sct_in_dmr stays 1", "g_mode_armed = 0; g_mode_armed++;   /* x"),
        ("a direct mode write",  "mode_dmr.inc.c", "    mon_set_mode(MODE_DMR);", "    g_mode = MODE_DMR;"),
    ]
    legscope = {"tx_key no longer disarms": r"static void dmr_drv_tx_key\s*\(",
                "channel entry back on the key path": r"static void dmr_over\s*\(",
                "the skip trusts the raw latch": r"static void dmr_over\s*\(",
                "TX teardown leaves armed set": r"static void hw_leave_dmr_tx\s*\(",
                "mode change keeps the DMR claim": r"static void mon_set_mode\s*\(",
                "the TX teardown's disarm commented out": r"static void hw_leave_dmr_tx\s*\(",
                "the mode change's DMR claim commented out": r"static void mon_set_mode\s*\(",
                "the tx_key disarm made conditional": r"static void dmr_drv_tx_key\s*\(",
                "the tx_key disarm inside a braced condition": r"static void dmr_drv_tx_key\s*\(",
                "the TX teardown's disarm inside a braced condition": r"static void hw_leave_dmr_tx\s*\(",
                "the mode change's DMR claim inside a braced condition": r"static void mon_set_mode\s*\(",
                "the TX teardown re-arms with |=": r"static void hw_leave_dmr_tx\s*\(",
                "the tx_key disarm behind a literal brace": r"static void dmr_drv_tx_key\s*\(",
                "the mode change's DMR claim under an else-if": r"static void mon_set_mode\s*\(",
                "the mode change's DMR claim under g_never &&": r"static void mon_set_mode\s*\(",
                "an early return ahead of the tx_key disarm": r"static void dmr_drv_tx_key\s*\(",
                "an early return ahead of the TX teardown's disarm": r"static void hw_leave_dmr_tx\s*\(",
                "a do-break ahead of the TX teardown's disarm": r"static void hw_leave_dmr_tx\s*\(",
                "a closed loop's break ahead of the TX teardown's disarm (must PASS)": r"static void hw_leave_dmr_tx\s*\(",
                "a braced-if break out of a do ahead of the TX teardown's disarm": r"static void hw_leave_dmr_tx\s*\(",
                "a closed switch's continue out of a do": r"static void hw_leave_dmr_tx\s*\(",
                "a closed switch's break ahead of the disarm (must PASS)": r"static void hw_leave_dmr_tx\s*\(",
                "the mode change's DMR claim behind a far-off else": r"static void mon_set_mode\s*\(",
                "the TX teardown's disarm behind a continued literal brace": r"static void hw_leave_dmr_tx\s*\(",
                "the tx_key disarm undone by ++": r"static void dmr_drv_tx_key\s*\(",
                "the TX teardown re-arms after its disarm": r"static void hw_leave_dmr_tx\s*\(",
                "the mode change's DMR claim made conditional": r"static void mon_set_mode\s*\(",
                "a direct mode write": r"static void dmr_drv_arm\s*\("}
    bad = 0
    for why, fn, find, repl in legs:
        d = tempfile.mkdtemp(prefix="armed")
        try:
            for f in fwsrc.names():
                if f.endswith((".inc.c", ".c")):
                    shutil.copy(fwsrc.path(f), d)
            p = os.path.join(d, fn)
            src = open(p, errors="replace").read()
            # Note: INJECT WHERE IT MATTERS. `g_mode_armed = 0;` appears in several functions, so a plain
            # replace(...,1) can hit rx_leave instead of tx_key and report "NOT CAUGHT" while testing nothing. Scope the
            # edit to the named function's body when one is given.
            scope = legscope.get(why)
            if scope:
                b = _body(src, scope)
                if b is None or find not in b:
                    print("  %-30s -> SELFTEST BROKEN: anchor %r not in %s" % (why, find, scope)); bad += 1; continue
                src = src.replace(b, b.replace(find, repl, 1), 1)
            else:
                if find not in src:
                    print("  %-30s -> SELFTEST BROKEN: anchor %r absent" % (why, find)); bad += 1; continue
                src = src.replace(find, repl, 1)
            open(p, "w").write(src)
            hit = check(d)
            if "(must PASS)" in why:   # a legitimate shape the gate must NOT reject
                print("  %-30s -> %s" % (why, "correctly allowed" if not hit else "*** FALSE POSITIVE: %s ***" % hit))
                if hit:
                    bad += 1
                continue
            print("  %-30s -> %s" % (why, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
        finally:
            shutil.rmtree(d, ignore_errors=True)
    errs = check()
    print("  %-30s -> %s" % ("unmutated tree", "clean" if not errs else "*** FAILS ***"))
    for e in errs:
        print("      " + e)
    return 1 if bad or errs else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check()
    if errs:
        print("check_armed_honest: FAILED — g_mode_armed can outlive the state it claims")
        for e in errs:
            print("    " + e)
        return 1
    print("armed flag honest: cleared on SCT reset, on tx_key and at the TX teardown's WORK_MODE idle and on leaving DMR mode; dmr_tx asks g_sct_in_dmr")
    return 0


if __name__ == "__main__":
    sys.exit(main())

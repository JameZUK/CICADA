#!/usr/bin/env python3
"""check_uptime_clock — the ONE uptime clock (g_boot_ms) must keep running: every timestamp quoted rests on it.

The fault ring's "when", `uptime`, `rf pllwd`'s "last no-lock at uptime" and every boot timing are stamped from
g_boot_ms, advanced FIRST in SysTick_Handler on both the kernel and the pre-kernel branch. A clock advanced only when
the console idle loop happens to see SysTick's COUNTFLAG LOSES every millisecond the console spends busy (8 presses
stamped with one ms), and everything timed on it is wrong.

  1. g_uptime_secs / g_uptime_ms do not come back (a second clock is the defect — P1).
  2. SysTick_Handler's FIRST statement is `g_boot_ms++;` — above the k_started split and its early return.
  3. TICKINT is switched off (SYSTICK_CSR_POLL) ONLY in the named console raw transfers; anywhere else it would
     silently stop the clock.
  4. The fault ring stamps from g_boot_ms.
  5. No loop is TIMED on k_ticks: k_ticks is frozen before the kernel starts (the pre-kernel SysTick branch returns
     before `k_ticks++`), so a `while(... k_ticks ...)` never ends in ESC-recovery mode — an STE tail timed that way
     holds the PA keyed with the tone on air until the 300 s interlock. Deadlines use g_boot_ms. Nor is a DEADLINE built
     on k_ticks in rf.inc.c (`k_ticks + N`): a PLL-watchdog retune hold built that way never expires in ESC-recovery
     mode, and the watchdog never runs again (an owed drive never repaid).

  6. No duration in SECONDS is converted to DWT cycles (`* 1000u * CYCLES_PER_MS`): the product wraps u32 above 35.79 s
     and DWT itself wraps there, so a stated 60 s runs 24 s and 180 s runs ~1 s (keys map, mic-vu, hw txlisten/ambecap —
     the last two keying the PA). A DWT stamp is also never compared against a ms budget across idle time (a tone busy
     test would read 'call active' every 35.79 s). Seconds-scale waits use g_boot_ms.

Code-only, token matching (R-C5). `--selftest` reintroduces each defect on a copy of the tree (R-C3).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
POLL_ALLOWED = {
    "dfu.inc.c": "`dfu` self-flash streaming — the tick must stay out of the page stream",
    "sct.inc.c": "`sct dlraw` / `sct wflash` — raw console transfers into the SCT",
}


def strip(src):
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//[^\n]*", " ", src)
    src = re.sub(r'"(?:\\.|[^"\\])*"', '""', src)
    return src


def units(root):
    return sorted(f for f in fwsrc.names(root) if f.endswith((".inc.c", ".h")) or f == "main.c")


# functions that may leave a loop on k_ticks: reached only from a kernel thread, so the kernel runs and k_ticks counts.
# A new entry needs the same reason.
KTICKS_EXIT_OK = {
    "radio_rx_service": "t_service only (rtos.inc.c) — the RX service window",
}


def _bal(src, i, o, c):
    d = 0
    for k in range(i, len(src)):
        d += src[k] == o; d -= src[k] == c
        if d == 0:
            return k
    return len(src)


def _kticks_body_exits(src, helpers=()):
    """(line, function, condition) for each `if(<cond>) break|return` inside a loop body whose cond reads k_ticks, a
    k_ticks helper (`static ... f(void){ return k_ticks...; }`), or a variable that body derived from either. Covers a
    BRACED exit (`if(c){ x; break; }`), taint through more than one assignment (a = k_ticks; b = a - t0;), and helpers
    like xch_now()."""
    out = []
    kt = r"\bk_ticks\b" + "".join(r"|\b%s\s*\(" % re.escape(h) for h in helpers)
    for m in re.finditer(r"\b(while|for)\s*\(", src):
        j = _bal(src, m.end() - 1, "(", ")") + 1
        while j < len(src) and src[j] in " \t\n":
            j += 1
        if j >= len(src) or src[j] != "{":
            continue
        body = src[j:_bal(src, j, "{", "}")]
        vs, grew = set(), True
        while grew:                                   # taint to a fixed point
            src_rx = kt + "".join(r"|\b%s\b" % re.escape(v) for v in vs)
            new = set(a.group(1) for a in re.finditer(r"\b(\w+)\s*=(?!=)\s*([^;]*)", body) if re.search(src_rx, a.group(2)))
            grew = not new <= vs; vs |= new
        for im in re.finditer(r"\bif\s*\(", body):
            ce = _bal(body, im.end() - 1, "(", ")")
            k = ce + 1
            while k < len(body) and body[k] in " \t\n":
                k += 1
            stmt = body[k:_bal(body, k, "{", "}") + 1] if k < len(body) and body[k] == "{" else body[ce + 1: body.find(";", ce) + 1]
            cond = body[im.end():ce]
            if re.search(r"\b(break|return)\b", stmt) and (re.search(kt, cond)
                                                         or any(re.search(r"\b%s\b" % re.escape(v), cond) for v in vs)):
                pos = j + im.start()
                fm = list(re.finditer(r"\n(?:__attribute__\(\([^)]*\)\)\s*)?static\s[^;{}()]*?\b(\w+)\s*\(", src[:pos]))
                out.append((src.count("\n", 0, pos) + 1, fm[-1].group(1) if fm else "?", " ".join(cond.split())[:60]))
    return out


def check(root=None):
    root = root or MON
    fails, checks = [], 0
    code = {fn: strip(open(fwsrc.path(fn, root), encoding="utf-8").read()) for fn in units(root)}

    checks += 1
    for fn, src in code.items():
        if re.search(r"\bg_uptime_(secs|ms)\b", src):
            fails.append("%s uses g_uptime_secs/g_uptime_ms — the lossy clock is retired; use g_boot_ms" % fn)

    checks += 1
    k = code.get("kernel.inc.c", "")
    m = re.search(r"void\s+SysTick_Handler\s*\(\s*void\s*\)\s*\{\s*([^;]*;)", k)
    if not m or not re.fullmatch(r"\s*g_boot_ms\s*\+\+\s*;", m.group(1)):
        fails.append("kernel.inc.c: SysTick_Handler's FIRST statement must be `g_boot_ms++;` (got %r)"
                     % (m.group(1).strip() if m else None))

    checks += 1
    for fn, src in code.items():
        if fn == "mon.h":
            continue
        if re.search(r"SYSTICK_CTRL\s*=[^;]*\bSYSTICK_CSR_POLL\b", src) and fn not in POLL_ALLOWED:
            fails.append("%s switches SysTick's interrupt off (SYSTICK_CSR_POLL) — that stops g_boot_ms; keep "
                         "SYSTICK_CSR_RUN, or add the site to POLL_ALLOWED with the reason" % fn)

    checks += 1
    d = code.get("devcheck.inc.c", "")
    stamps = re.findall(r"\be->ms\s*=\s*([^;]+);", d)
    if not stamps:
        fails.append("devcheck.inc.c: no fault-ring timestamp (e->ms = ...) found")
    for rhs in stamps:   # EVERY stamp (there are two: the RAM ring and the .noinit log) — one bad one is enough
        if rhs.strip() != "g_boot_ms":
            fails.append("devcheck.inc.c: a fault-ring stamp uses %r — every e->ms must come from g_boot_ms"
                         % rhs.strip())
    # the k_ticks HELPERS, derived from the tree: a function whose body is `return <expr reading k_ticks>;`, of ANY
    #   return type (`static int radio_carrier_recent(void)`, tsw_gps_fresh()), to a fixed point (a helper of a helper),
    #   and applied to the loop HEADER as well as the body (`while((uint32_t)(xch_now() - t0) < N)`).
    KT_HELPERS, grew = set(), True
    while grew:
        kt_rx = r"\bk_ticks\b" + "".join(r"|\b%s\s*\(" % re.escape(h) for h in sorted(KT_HELPERS))
        new = {h.group(1) for src in code.values() for h in re.finditer(
            r"static\s+(?:inline\s+)?[\w \t\*]+?\b(\w+)\s*\(\s*void\s*\)\s*\{\s*return\s+([^;]*);\s*\}", src)
            if re.search(kt_rx, h.group(2))}
        grew = not new <= KT_HELPERS; KT_HELPERS |= new
    KT_HELPERS = sorted(KT_HELPERS)
    kt_hdr = r"\bk_ticks\b" + "".join(r"|\b%s\s*\(" % re.escape(h) for h in KT_HELPERS)
    checks += 1
    for fn, src in code.items():
        for m in re.finditer(r"\b(while|for)\s*\(", src):
            i, depth = m.end(), 1
            while i < len(src) and depth:
                depth += {"(": 1, ")": -1}.get(src[i], 0); i += 1
            if re.search(kt_hdr, src[m.end():i]):
                fails.append("%s:%d a %s loop is timed on k_ticks — frozen before the kernel starts; use g_boot_ms"
                             % (fn, src.count("\n", 0, m.start()) + 1, m.group(1)))
    # a loop that EXITS on k_ticks from its body, not only its header (`el = k_ticks - t0; if(el >= escape) break;` — a
    # PA backstop frozen in ESC recovery with PE5 high).
    for fn, src in code.items():
        for ln, func, cond in _kticks_body_exits(src, KT_HELPERS):
            if func in KTICKS_EXIT_OK:
                continue
            fails.append("%s:%d %s() leaves a loop on a k_ticks reading (`if(%s) break/return`) — frozen before the kernel "
                         "starts; use g_boot_ms, or declare the function in KTICKS_EXIT_OK" % (fn, ln, func, cond))
    for m in re.finditer(r"\bk_ticks\s*\+", code.get("rf.inc.c", "")):
        fails.append("rf.inc.c:%d builds a deadline on k_ticks (`k_ticks +`) — frozen before the kernel starts, so it "
                     "never expires in ESC-recovery mode; use g_boot_ms" % (code["rf.inc.c"].count("\n", 0, m.start()) + 1))
    # the RF/FM slice reads no k_ticks at all: the FM over's display tick, the TBST duration and the AT1846S write
    # ring's stamps on k_ticks freeze in ESC recovery (the display stops tracking, `rf tbst` reads 0)
    checks += 1
    # and the arm executor (its whole-arm ceiling) and the device checks (paproof's PA backstop)
    for fn in ("rf.inc.c", "mode_fm.inc.c", "arm_table.inc.c", "devcheck.inc.c"):
        for m in re.finditer(r"\bk_ticks\b", code.get(fn, "")):
            fails.append("%s:%d reads k_ticks — frozen in ESC recovery; this slice times on g_boot_ms"
                         % (fn, code[fn].count("\n", 0, m.start()) + 1))
    # the PA-hot stopwatch (`hw txlast keyed=`, R-B2's PA-on figure) times a key of up to 300 s: on DWT it wraps at
    # 35.8 s (a 60 s key reads ~24 s). It runs on g_boot_ms.
    checks += 1
    rfc = code.get("rf.inc.c", "")
    # the slot gate's armed-window / last-fast-edge telemetry spans the whole key (up to 300 s)
    if re.search(r"DWT_CYCCNT\s*-\s*g_sgi_t0|g_sgi_t0\s*=\s*DWT_CYCCNT", rfc) or "g_sgi_t0 = g_boot_ms;" not in rfc:
        fails.append("rf.inc.c: the slot gate's arm stamp (g_sgi_t0) is not on g_boot_ms — DWT wraps at 35.8 s, so `gate ARMED "
                     "for` and the last sub-20 ms edge read wrong on any key longer than that")
    if re.search(r"DWT_CYCCNT\s*-\s*g_pahot_t0|g_pahot_t0\s*=\s*DWT_CYCCNT", rfc) or "g_pahot_t0 = g_boot_ms;" not in rfc:
        fails.append("rf.inc.c: the PA-hot stopwatch (g_pahot_t0) is not on g_boot_ms — DWT wraps at 35.8 s, inside a 300 s key "
                     "")
    # nor the DMR over's sustain loop: a ~4/s ui_tick cadence on k_ticks never repaints an over keyed in ESC recovery
    # (the same class as the FM over's display tick)
    checks += 1
    sm = re.search(r"static void dmr_drv_tx_sustain\(const engine_ctx \*c\)\{(.*?)\n\}", code.get("mode_dmr.inc.c", ""), re.S)
    if not sm:
        fails.append("mode_dmr.inc.c: dmr_drv_tx_sustain() not found — the D4-5 rule has nothing to check")
    elif re.search(r"\bk_ticks\b", sm.group(1)):
        fails.append("mode_dmr.inc.c: dmr_drv_tx_sustain() reads k_ticks — frozen in ESC recovery; the over's UI cadence "
                     "times on g_boot_ms")
    checks += 1
    for fn, src in code.items():
        for m in re.finditer(r"\*\s*1000u?\s*\*\s*CYCLES_PER_MS\b|\b1000u?\s*\*\s*CYCLES_PER_MS\s*\*", src):
            fails.append("%s:%d converts seconds to DWT cycles (`%s`) — wraps u32 past 35.79 s; time it on g_boot_ms"
                         % (fn, src.count("\n", 0, m.start()) + 1, m.group(0).strip()))
    return fails, checks


def selftest():
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    _MC, _EN = fw("main.c"), fw("engine.inc.c")
    import shutil, tempfile
    d = tempfile.mkdtemp(prefix="uptimeclock")
    bad = 0
    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        cases = [
            ("a loop HEADER timed on a k_ticks helper (xch_now)",
             "kernel.inc.c", "static volatile uint32_t g_boot_ms = 0;",
             "static volatile uint32_t g_boot_ms = 0;\nstatic void zz_gx4a(void){ uint32_t t0 = xch_now(); "
             "while((uint32_t)(xch_now() - t0) < 5u){ } }"),
            ("a body exit on an int-returning k_ticks predicate",
             "kernel.inc.c", "static volatile uint32_t g_boot_ms = 0;",
             "static volatile uint32_t g_boot_ms = 0;\nstatic void zz_gx4b(void){ for(;;){ if(radio_carrier_recent()) break; } }"),
            ("the lossy counter comes back",
             "main.c", _MC, code_mutant(_MC, r"if\(SYSTICK_CTRL & SYSTICK_COUNTFLAG\)\{(?P<x>)\s*bl_rx_service\(\);",
                                        " if(++g_uptime_ms>=1000u){}")),
            ("the clock moves below the pre-kernel early return",
             "kernel.inc.c", "    g_boot_ms++;",
             "    pa_supervisor_tick();\n    g_boot_ms++;"),
            ("rf.inc.c turns TICKINT off pre-kernel again",
             "rf.inc.c", "SYSTICK_CTRL=SYSTICK_CSR_RUN;  /* SysTick 1ms, HCLK, TICKINT always",
             "SYSTICK_CTRL=(k_started?SYSTICK_CSR_RUN:SYSTICK_CSR_POLL);  /* SysTick 1ms, HCLK, TICKINT always"),
            ("the fault ring stamps from another clock",
             "devcheck.inc.c", "e->ms = g_boot_ms;", "e->ms = k_ticks;"),
            ("the STE tail is timed on k_ticks again",
             "rf.inc.c", "while((uint32_t)(g_boot_ms - t0) < STE_TAIL_MS){", "while((uint32_t)(k_ticks - t0) < STE_TAIL_MS){"),
            ("the PLL watchdog's retune hold is a k_ticks deadline again",
             "rf.inc.c", "g_pllwd_hold_until = g_boot_ms + PLLWD_RETUNE_HOLD_MS;",
             "g_pllwd_hold_until = k_ticks + PLLWD_RETUNE_HOLD_MS;"),
            ("the TBST duration is timed on k_ticks again",
             "rf.inc.c", "g_tbst_ms_last = (uint32_t)(g_boot_ms - g_tbst_t0);", "g_tbst_ms_last = (uint32_t)(k_ticks - g_tbst_t0);"),
            ("the FM over times on k_ticks again (its display tick runs on the UI thread)",
             "mode_fm.inc.c", "    uint32_t last = DWT_CYCCNT, el = 0;\n",
             "    uint32_t last = DWT_CYCCNT, el = 0; uint32_t _k = k_ticks; (void)_k;\n"),
            ("keys map converts seconds to DWT cycles again",
             "panel.inc.c", "while((uint32_t)(g_boot_ms - t0) < secs * 1000u){",
             "while((uint32_t)(DWT_CYCCNT - t0) < secs * 1000u * CYCLES_PER_MS){"),
            ("the slot gate's arm stamp is DWT again",
             "rf.inc.c", "    g_sgi_t0 = g_boot_ms; g_sgi_lastfast = 0;", "    g_sgi_t0 = DWT_CYCCNT; g_sgi_lastfast = 0;"),
            ("the PA-hot stopwatch is DWT again",
             "rf.inc.c", "    if(!g_tx_active){ g_pahot_t0 = g_boot_ms;", "    if(!g_tx_active){ g_pahot_t0 = DWT_CYCCNT;"),
            ("paproof's PA backstop exits on k_ticks again",
             "devcheck.inc.c", "        el = g_boot_ms - t0;", "        el = k_ticks - t0;"),
            ("keys map leaves its loop on a k_ticks reading in the BODY",
             "panel.inc.c", "    while((uint32_t)(g_boot_ms - t0) < secs * 1000u){",
             "    for(;;){ uint32_t _e = k_ticks - t0; if(_e >= secs * 1000u) break;"),
            ("a BRACED exit on a k_ticks reading in the body",
             "panel.inc.c", "    while((uint32_t)(g_boot_ms - t0) < secs * 1000u){",
             "    for(;;){ uint32_t _e = k_ticks - t0; if(_e >= secs * 1000u){ puts_(\"x\"); break; }"),
            ("a TWO-step taint (a = k_ticks; b = a - t0)",
             "panel.inc.c", "    while((uint32_t)(g_boot_ms - t0) < secs * 1000u){",
             "    for(;;){ uint32_t _a = k_ticks; uint32_t _b = _a - t0; if(_b >= secs * 1000u) break;"),
            ("an exit through a k_ticks HELPER (xch_now)",
             "panel.inc.c", "    while((uint32_t)(g_boot_ms - t0) < secs * 1000u){",
             "    for(;;){ if((uint32_t)(xch_now() - t0) >= secs * 1000u) break;"),
            ("the whole-arm budget is k_ticks again",
             "arm_table.inc.c", "    uint32_t el = (uint32_t)(g_boot_ms - g_arm_t0);", "    uint32_t el = (uint32_t)(k_ticks - g_arm_t0);"),
            ("the DMR over's sustain loop times on k_ticks again (its UI cadence runs on the UI thread)",
             "mode_dmr.inc.c", "    uint32_t last = DWT_CYCCNT, elapsed = 0;   /* wrap-safe elapsed (DWT wraps at 35.8s) */",
             "    uint32_t last = DWT_CYCCNT, elapsed = 0; uint32_t _k = k_ticks; (void)_k;"),
            ("hw txlisten converts seconds to DWT cycles again",
             "engine.inc.c", _EN, code_mutant(_EN, r"(?P<x>while\(\(uint32_t\)\(g_boot_ms - t0\) < secs\*1000u\)\{)\s*"
                                                    r"if\(io_abort_requested\(\)\) break;\s*#ifndef TXL_FAULT_HOLD_UNGUARDED",
                                              "while((uint32_t)(DWT_CYCCNT - t0) < secs*1000u*CYCLES_PER_MS){")),
        ]
        for name, fn, old, new in cases:
            p = os.path.join(d, fn)
            orig = open(p, encoding="utf-8").read()
            if old not in orig:
                print("  SELFTEST BROKEN: anchor missing for %r in %s" % (name, fn)); bad += 1; continue
            open(p, "w", encoding="utf-8").write(orig.replace(old, new, 1))
            f, _ = check(d)
            open(p, "w", encoding="utf-8").write(orig)
            print("  %s  %s" % ("caught" if f else "MISSED", name))
            if not f:
                bad += 1
        f, _ = check(d)
        if f:
            print("  clean copy fails: %s" % f); bad += 1
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    fails, n = check()
    for f in fails:
        print("FAIL  " + f)
    print("uptime clock: %d checks, %s" % (n, "PASS" if not fails else "%d FAIL" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())

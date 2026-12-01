#!/usr/bin/env python3
"""check_wait_budgets.py — a BLOCKING WAIT MUST NOT DEFEAT THE WATCHDOG, AND MUST BE BOUNDED.

The watchdog is the last-resort recovery for a wait that does not return. Kicking it from inside the wait makes an
unbounded blocking path UNKILLABLE: a boot arm blocked on t_service holding g_bus leaves the console unanswered ("SYNC
FAILED (no pong)"), the radio cannot self-recover, and it has to be power-cycled by hand. The temptation is real —
stock's per-field reply budgets (200 ms, 1500 ms for VOCODER_SEL) can approach the IWDG period — but a wait must be made
SHORT ENOUGH to be safe. It must never be made unkillable so that it can be long.

The invariants, all mechanical:

  1. NO `wdt_kick()` inside a blocking wait primitive. These are the functions whose whole job is to spin until a device
     answers; if one of them can outlive the IWDG, shortening it is the fix.

  2. The arm's per-field wait is CLAMPED TO A WHOLE-ARM CEILING. Per-field budgets are not a safety property on their
     own: ~20 mode-3 fields x 200 ms is 4 s, and the boot arm retries, all of it holding g_bus. arm_expect_ms() must
     clamp against arm_budget_left(), and ARM_TOTAL_MS must exist.

  3. THE ECHO WAIT IS TIMED IN REAL TIME, AND THE VOCODER BUDGET COVERS THE LOAD. A sct_wait_field_echo() that counts
     POLLS runs out early — a pass is faster than 1 ms whenever RDY is already low, so the VOCODER_SEL=0x04 wait ends at
     ~1.2 s, before the ~1.575 s vocoder load (g_fieldpol), and the arm sends VOCODER_SEL=0x10 into the load; whether
     the SCT survives then depends on code layout (one radio hung on 2 of 8 builds). So: the wait loop must be bounded
     by DWT_CYCCNT, ARM_ECHO_VOCODER_MS must be >= the measured load in g_fieldpol, and ARM_TOTAL_MS must exceed it.

  4. NO DEVICE WAIT IS BOUNDED BY AN ITERATION COUNT — rule 3's class, generalised. Counted loops measured far from
     their captions: hpi_wait_ready's 300000 spins (~20 ms), an SCT boot poll captioned "4 s" that really ran ~20 s, an
     LXTAL wait of ~0.15 s against a datasheet start-up of 1.8 s, the ADC/IWDG/RTC/USB/I2C/keypad spins. Any loop that
     polls a hardware register or spins on a volatile counter must reference a real-time bound (DWT deadline,
     rf_msdelay, dwt_delay_us, wait_ms_or_key, k_ticks, ...) or be on COUNT_ALLOWED with a reason saying why its count
     is NOT a time budget (bounded by data, or a datasheet margin > 50x). Diagnostic-only HYBRID_* builds are excluded:
     they never reach the image.

Run standalone, or as an order-only prerequisite of the monitor build (like check_rf_init.py).
`--selftest` proves the gate by reintroducing each fault into a copy.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import check_gpio_rmw   # the one path-aware mutex walk (i2c_bracket_faults)
MON = fwsrc.MON
# functions that BLOCK waiting on a device — a kick inside any of these hides a hang
WAIT_FUNCS = [
    ("sct.inc.c", "sct_wait_field_echo"),
    ("sct.inc.c", "sct_wait_drain_f"),
    ("sct.inc.c", "sct_query"),
    ("voice.inc.c", "chand_wait_ready_ms"),
]


def _strip_comments(src):
    """Remove /* ... */ and // ... so a gate cannot be satisfied by its own prose."""
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    return re.sub(r"//[^\n]*", " ", src)


def _body(path, fn):
    """Return the source text of `fn` in `path`, or None."""
    src = open(path, encoding="utf-8", errors="replace").read().split("\n")
    pat = re.compile(r"^\s*static\s+[\w \*]+\b%s\s*\(" % re.escape(fn))
    start = next((i for i, l in enumerate(src) if pat.match(l)), None)
    if start is None:
        return None
    depth, i = 0, start
    while i < len(src):
        depth += src[i].count("{") - src[i].count("}")
        if depth <= 0 and i > start:
            break
        i += 1
    return "\n".join(src[start:i + 1])


# ── invariant 4: count-bounded device polls ─────────────────────────────────────────────────────
_HW = re.compile(r"\b(GD_IDR|REG\(|_STAT\b|ISTR|RCU_[A-Z]+|RTC_CTL|ADC_STAT|IWDG_STAT|FMC_[A-Z]+|hpi_read_byte)\b"
                 r"|volatile\s+(u?int\d*_t|int|unsigned)\s+\w+\s*=\s*0")
_TIME = re.compile(r"\b(DWT_CYCCNT|DWT_CYCCNT_LOCAL|dwt_passed|dwt_delay_us|rf_msdelay|k_ticks|k_sleep|wait_ms_or_key|"
                   r"usb_poll_delay_ms|hpi_wait_ready|hpi_wait_ready_ms|sct_usdelay|chand_wait_ready_ms|rf_delay)\b")
_DRAIN = re.compile(r"!\s*\(\s*GD_IDR\s*&\s*HPI_RDY\s*\)|sct_rd_frame\(|budget\s*>|bgot\s*<")
# (file, loop-condition as normalised text) -> why the count is NOT a time budget.
COUNT_ALLOWED = {
    ("sct.inc.c", "(volatile uint32_t i=0;i<g_hpi_delay;i++)"):
        "HPI strobe width: stock hpi_strobe_delay is also a 21-count loop; CT3258 Table 12-9 min pulse is 1.5 DSP clocks, ours ~1-2 us (>50x)",
    ("flash.inc.c", "(volatile int i=0;i<8;i++)"):
        "SPI-flash bit-bang edge padding; GD25LQ128 clocks to 104 MHz, so no minimum width is at stake",
    ("sct.inc.c", "(scanned < SCT_RESYNC_MAX)"): "bounded by BYTES scanned for the frame magic, not time",
    ("sct.inc.c", "(int i=0;i<len;i++)"): "copies a frame of known length",
    ("sct.inc.c", "(uint32_t i=0;i<n;i++)"): "writes/reads n bytes of a buffer",
    ("audio.inc.c", "(unsigned i=0;i<HWSNAP_N;i++)"): "register snapshot table walk",
    ("beep.inc.c", "(uint32_t p = 0; p < 5u; p++)"): "the ISR snapshot copies the 5 GPIO ports once per tune — a fixed walk, not a wait",
    ("tones.inc.c", "(int pt = 0; pt < 5; pt++)"): "prints the 5 GPIO ports' registers once (diagnostic) — a fixed walk, not a wait",
    ("cmd_sys.inc.c", "(uint32_t i=0;i<n;i++)"): "peek/poke of n words",
    ("rf.inc.c", "(int p = 0; p < 5; p++)"): "GPIO port snapshot table walk",
    ("panel.inc.c", "(;;)"): "interactive keypad diagnostic, exits on a key; its settles are dwt_delay_us",
    ("panel.inc.c", "(int col=0; col<8; col++)"): "keypad matrix columns; settle is dwt_delay_us(KP_SETTLE_US)",
    ("panel.inc.c", "(int col=0;col<8;col++)"): "keypad matrix columns; settle is dwt_delay_us(KP_SETTLE_US)",
    ("panel.inc.c", "(int col = 0; col < KM_COLS; col++)"): "keypad matrix columns; settle is dwt_delay_us(KP_SETTLE_US)",
    ("panel.inc.c", "(int c=0;c<8;c++)"): "keypad matrix columns; settle is dwt_delay_us(KP_SETTLE_US)",
}


def _strip_all(s):
    """Blank comments and string contents (length-preserving) and #if HYBRID* blocks."""
    out, i, n = [], 0, len(s)
    while i < n:
        if s.startswith("/*", i):
            j = s.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", s[i:j])); i = j; continue
        if s.startswith("//", i):
            j = s.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j; continue
        if s[i] == '"':
            j = i + 1
            while j < n and s[j] != '"':
                j += 2 if s[j] == "\\" else 1
            out.append('"' + " " * (j - i - 1) + '"'); i = j + 1; continue
        out.append(s[i]); i += 1
    # each level is [is_hybrid, skipping]: the #else of an `#ifdef HYBRID_*` IS the image (blanking it with the hybrid
    # arm would leave a wait there unchecked); the #else of an `#ifndef HYBRID_*` is the hybrid arm and is skipped
    lines, stack, res = "".join(out).split("\n"), [], []
    for l in lines:
        m = re.match(r"\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", l)
        if m:
            k, a = m.group(1), m.group(2)
            # `#if !defined(HYBRID_*)` IS the image (the ifndef form): matching "HYBRID" in the text would put it in
            #   skip mode, so a count-bounded spin in that arm would never be checked
            neg = bool(re.match(r"\s*!\s*defined\s*\(?\s*\w*HYBRID", a))
            if k == "ifdef": stack.append(["HYBRID" in a, "HYBRID" in a])
            elif k == "if": stack.append(["HYBRID" in a, ("HYBRID" in a) and not neg])
            elif k == "ifndef": stack.append(["HYBRID" in a, False])
            elif k == "else" and stack and stack[-1][0]: stack[-1][1] = not stack[-1][1]
            elif k == "elif" and stack: stack[-1] = ["HYBRID" in a, ("HYBRID" in a) and not neg]
            elif k == "endif" and stack: stack.pop()
            res.append(""); continue
        res.append("" if any(lv[1] for lv in stack) else l)
    return "\n".join(res)


def count_bounded_polls(root):
    """[(file, line, cond)] for loops that poll hardware / spin with no real-time bound."""
    hits = []
    names = sorted(f for f in fwsrc.names(root) if f.endswith(".inc.c")) + ["main.c", "usb_cdc.c", "st7735.c"]
    for f in names:
        path = fwsrc.path(f, root)
        if not os.path.exists(path):
            continue
        raw = open(path, encoding="utf-8", errors="replace").read()
        s = _strip_all(raw)
        for m in re.finditer(r"\b(for|while)\s*\(", s):
            i = m.end() - 1; d = 0; j = i
            while j < len(s):
                if s[j] == "(": d += 1
                elif s[j] == ")":
                    d -= 1
                    if d == 0: break
                j += 1
            cond = s[i:j + 1]; k = j + 1
            while k < len(s) and s[k] in " \t\n": k += 1
            if k < len(s) and s[k] == "{":
                d = 0; e = k
                while e < len(s):
                    if s[e] == "{": d += 1
                    elif s[e] == "}":
                        d -= 1
                        if d == 0: break
                    e += 1
                body = s[k:e + 1]
            else:
                e = s.find(";", k); body = s[k:e + 1]
            w = cond + body
            if not _HW.search(w) or _TIME.search(w) or _DRAIN.search(cond):
                continue
            nc = re.sub(r"\s+", " ", cond)
            if (f, nc) in COUNT_ALLOWED:
                continue
            hits.append((f, raw.count("\n", 0, m.start()) + 1, nc))
    return hits


def unkicked_key_loops(root):
    """console loops that run until the OPERATOR presses a key (`for(;;){ if(io_rx_ready()) break; ...}` or
    `while(!io_rx_ready()){...}`) must kick the watchdog: they can run as long as the operator likes, wait_ms_or_key
    deliberately does not kick ("the caller's loop owns liveness"), and nothing else does while a command holds the
    console — an unkicked loop (ledscan, btns, keymon, hop auto/run) resets the radio ~17-26 s in. A loop with its own
    deadline (a `timeout` exit / DFU_RX_MS) is bounded and exempt. Returns [(file, line)]."""
    out = []
    for f in fwsrc.names(root):
        if not f.endswith(".inc.c"):
            continue
        src = open(fwsrc.path(f, root), encoding="utf-8", errors="replace").read()
        src = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), src, flags=re.S)
        src = re.sub(r"//[^\n]*", " ", src)
        for m in re.finditer(r"\b(for\s*\(\s*;\s*;\s*\)|while\s*\(\s*!\s*io_rx_ready\s*\(\s*\)\s*\))\s*\{", src):
            i, d = m.end(), 1
            while d and i < len(src):
                d += src[i] == "{"; d -= src[i] == "}"; i += 1
            body = src[m.end():i]
            keyexit = m.group(1).startswith("while") or re.search(r"if\s*\(\s*io_rx_ready\s*\(\s*\)\s*\)", body)
            bounded = re.search(r"\btimeout\b|DFU_RX_MS", body)
            # console_loop_alive, not a bare wdt_kick: the kick feeds the IWDG but not the stall supervisor's console
            # beat, so an operator-paced loop that only kicks still writes the stall witness at 90 s and soft-resets at
            # 360 s
            if keyexit and not bounded and not re.search(r"\bconsole_loop_alive\s*\(", body):
                out.append((f, src[:m.start()].count("\n") + 1))
    return out


def check(root=MON):
    errs = []

    # the dashboard releases dispatch()'s bus for its session (else the RX service runs deaf behind it)
    ms = open(fwsrc.path("misc_cmds.inc.c", root), encoding="utf-8", errors="replace").read()
    dm = re.search(r"\n    k_mutex_unlock\(&g_bus\);\n    while\(!io_rx_ready\(\)\)\{(.*?)\n    \}\n    k_mutex_lock\(&g_bus\);", ms, re.S)
    # `dash icons` too: the same operator-paced wait, released the same way (one line, 8-space indent)
    if not re.search(r"\n        k_mutex_unlock\(&g_bus\);\n        while\(!io_rx_ready\(\)\)\{[^\n]*\}\n        k_mutex_lock\(&g_bus\);", ms):
        errs.append("misc_cmds.inc.c: `dash icons` holds g_bus for its whole session again — the RX service, PLL watchdog "
                    "and call_service starve while the sheet is up")
    # the bare `dash` has no paint session at all — the panel thread t_ui paints the live screen — so there is no loop
    # to hold g_bus across. The rule: cmd_dash never calls ui_tick().
    cd = re.search(r"\nstatic void cmd_dash\(int argc, char \*argv\[\]\)\s*\{(.*?)\n\}\n", ms, re.S)
    if not cd or re.search(r"\bui_tick\s*\(", re.sub(r"/\*.*?\*/", "", cd.group(1), flags=re.S)):
        errs.append("misc_cmds.inc.c: `dash` paints from the console again — a console paint loop held g_bus per frame "
                    " and painted beside t_ui; the panel thread paints the live screen")

    # the other operator-paced loops: keymon, btns, keys map and ledscan must not hold dispatch()'s g_bus for their
    # whole session (RX service, PLL watchdog, call_service starved). Each releases it before its loop, re-takes it
    # after; the panel scanners take it per scan pass (the LCD bus = the keypad columns).
    pn = open(fwsrc.path("panel.inc.c", root), encoding="utf-8", errors="replace").read()
    cs = open(fwsrc.path("cmd_sys.inc.c", root), encoding="utf-8", errors="replace").read()
    for src, fn, loop, per_pass in ((pn, "cmd_keymon", r"for\(;;\)\{", True), (pn, "cmd_btns", r"for\(;;\)\{", True),
                                    (pn, "cmd_keys_map", r"while\(\(uint32_t\)\(g_boot_ms - t0\)", True),
                                    (cs, "cmd_ledscan", r"for\(int port=p0;", False)):
        m = re.search(r"\nstatic void " + fn + r"\([^)]*\)\s*\{(.*?)\n\}", src, re.S)
        b = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S) if m else ""
        ok = bool(re.search(r"k_mutex_unlock\(&g_bus\);\s*" + loop, b)) and b.count("k_mutex_lock(&g_bus);") >= (2 if per_pass else 1)
        if per_pass:
            ok = ok and bool(re.search(r"console_loop_alive\(\);\s*k_mutex_lock\(&g_bus\);", b))
            # the pass must also GIVE IT BACK: every path through one loop body releases g_bus (the same path-aware walk
            # as rule 6b's g_i2c, one implementation). Without it, deleting the per-pass unlock would pass — the scan
            # would then hold the bus for the rest of the session.
            lm = re.search(loop, b)
            if lm:
                k0 = b.find("{", lm.start())
                d, k1 = 0, k0
                for k1 in range(k0, len(b)):
                    d += b[k1] == "{"; d -= b[k1] == "}"
                    if d == 0:
                        break
                for why in check_gpio_rmw.i2c_bracket_faults(b[k0:k1 + 1], mutex="g_bus", prims=False):
                    errs.append("%s: %s's scan pass %s"
                                % ("panel.inc.c" if src is pn else "cmd_sys.inc.c", fn, why))
        if not ok:
            errs.append("%s: %s holds dispatch()'s g_bus for its whole operator-paced session again (or no longer takes it per "
                        "scan pass) — the RX service, PLL watchdog and call_service starve while it runs"
                        % ("panel.inc.c" if src is pn else "cmd_sys.inc.c", fn))

    for f, line in unkicked_key_loops(root):
        errs.append("%s:%d: a console loop that runs until a KEY never kicks the watchdog — the IWDG resets the radio\n"
                    "      ~17-26 s in, and the stall supervisor at 90/360 s (wait_ms_or_key does not kick; the caller's loop owns "
                    "liveness). Call console_loop_alive()." % (f, line))

    # ── 4. no device wait bounded by an iteration count (see the header) ─────────────────────────
    for f, line, cond in count_bounded_polls(root):
        errs.append("%s:%d: loop %s polls hardware / spins with NO real-time bound — its length is\n"
                    "      set by code speed. Bound it with a DWT deadline (mon.h dwt_passed /\n"
                    "      dwt_delay_us / wait_ms_or_key / rf_msdelay), or, if the count is genuinely NOT a\n"
                    "      time budget, add it to COUNT_ALLOWED with the reason." % (f, line, cond))

    # ── 1. no watchdog kick inside a blocking wait ───────────────────────────────────────────────
    for fname, fn in WAIT_FUNCS:
        path = fwsrc.path(fname, root)
        if not os.path.exists(path):
            continue
        body = _body(path, fn)
        if body is None:
            continue
        # comments blanked as a WHOLE (newlines kept), not line by line: a per-line split only removes text after a `/*`
        # on the same line, so a block comment's continuation line that merely MENTIONS wdt_kick would read as code and
        # fail the build (R-C5, the substring class).
        blanked = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), body, flags=re.S)
        for n, line in enumerate(blanked.split("\n"), 1):
            code = line.split("//")[0]
            if "wdt_kick" in code:
                errs.append(
                    "%s: wdt_kick() INSIDE the blocking wait %s() (line %d of the function).\n"
                    "      That defeats the IWDG in the one path that can hang, which once\n"
                    "      left a radio's console dead and needed a hand power-cycle. Shorten the\n"
                    "      wait or bound its caller — do not make it unkillable." % (fname, fn, n))

    # ── 2. the arm's field wait is clamped to a whole-arm ceiling ────────────────────────────────
    arm = fwsrc.path("arm_table.inc.c", root)
    if os.path.exists(arm):
        txt = open(arm, encoding="utf-8", errors="replace").read()
        if "ARM_TOTAL_MS" not in txt:
            errs.append("arm_table.inc.c: ARM_TOTAL_MS is gone — the whole-arm ceiling is what keeps\n"
                        "      the boot arm from blocking t_service for seconds. Per-field budgets\n"
                        "      alone are not a safety property.")
        body = _body(arm, "arm_expect_ms")
        if body is None:
            errs.append("arm_table.inc.c: arm_expect_ms() not found — the per-field budget must exist\n"
                        "      and must clamp to the arm ceiling.")
        # STRIP COMMENTS BEFORE CHECKING: a comment inside arm_expect_ms() that MENTIONS `arm_budget_left()` in prose
        # would satisfy a substring test, so the injected fault (`left = 60000u`, the clamp removed) would read as
        # clamped and the gate would print PASS on broken code (R-C5). Match the CALL in code, never the word anywhere.
        elif "arm_budget_left" not in _strip_comments(body):
            errs.append("arm_table.inc.c: arm_expect_ms() does not clamp against arm_budget_left().\n"
                        "      An unclamped per-field budget lets a full arm run to\n"
                        "      (fields x budget) with g_bus held.")

        # every arm_step_run() OUTSIDE run_table_n() starts its own arm budget first: the clamp reads g_arm_t0, and a
        # stale one (the last real arm's start) collapses the step's wait to 0 — `diag naktest` then cannot read the
        # very NAK it exists to prove
        acode = _strip_comments(txt)
        for m in re.finditer(r"arm_step_run\(&", acode):
            fn_start = acode.rfind("\nstatic ", 0, m.start())
            if acode.startswith("\nstatic int run_table_n(", fn_start):
                continue
            if not re.search(r"g_arm_t0 = g_boot_ms;",  acode[max(fn_start, m.start() - 600):m.start()]):
                errs.append("arm_table.inc.c: arm_step_run() called outside run_table_n() without starting the arm budget\n"
                            "      (g_arm_t0 = g_boot_ms) — a stale g_arm_t0 collapses its wait to 0.")
    # ── 3. time-based echo wait; the vocoder budget covers the measured load ─────────────────
    sct = fwsrc.path("sct.inc.c", root)
    if os.path.exists(sct) and os.path.exists(arm):
        eb = _body(sct, "sct_wait_field_echo")
        code = _strip_comments(eb or "")
        loop = re.search(r"for\s*\(([^;]*);([^;]*);", code)
        if not loop or "DWT_CYCCNT" not in loop.group(2):
            errs.append("sct.inc.c: sct_wait_field_echo()'s loop is not bounded by DWT_CYCCNT (real\n"
                        "      time). A pass-count budget ends early by an amount set by code speed —\n"
                        "      the boot hang (VOCODER_SEL sent into the vocoder load).")
        stxt = open(sct, encoding="utf-8", errors="replace").read()
        m = re.search(r"\{\s*0x10u,\s*0x04u,[^}]*\{\s*0u,\s*(\d+)u", stxt)
        atxt = _strip_comments(open(arm, encoding="utf-8", errors="replace").read())
        vb = re.search(r"#define\s+ARM_ECHO_VOCODER_MS\s+(\d+)u?", atxt)
        tot = re.search(r"#define\s+ARM_TOTAL_MS\s+(\d+)u?", atxt)
        if not (m and vb and tot):
            errs.append("cannot find g_fieldpol's VOCODER_SEL=AMBE load, ARM_ECHO_VOCODER_MS or\n"
                        "      ARM_TOTAL_MS — the vocoder-budget invariant cannot be checked.")
        else:
            load, vbud, total = int(m.group(1)), int(vb.group(1)), int(tot.group(1))
            if vbud < load:
                errs.append("arm_table.inc.c: ARM_ECHO_VOCODER_MS=%d < the measured vocoder load %d ms\n"
                            "      (g_fieldpol) — the arm would send the next VOCODER_SEL into the load."
                            % (vbud, load))
            if total <= vbud:
                errs.append("arm_table.inc.c: ARM_TOTAL_MS=%d does not exceed ARM_ECHO_VOCODER_MS=%d —\n"
                            "      the whole-arm ceiling alone would cut the vocoder wait short."
                            % (total, vbud))
    return errs


def _selftest():
    """Prove the gate by REINTRODUCING each fault into a scratch copy."""
    import shutil, tempfile
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    pn = fw("panel.inc.c")
    ok = True
    for name, fname, find, repl in [
        # Note: the counter is g_rx_echo_polls (it holds POLL ITERATIONS, not milliseconds). A selftest whose injection
        # no longer applies after a rename reports "anchor missing" — that is the gate working: an injection that does
        # not apply proves nothing, and audit_gates fails the build for it.
        ("dash paints from the console again", "misc_cmds.inc.c",
         "    backlight(1); g_dash_idle = 1;\n    ui_return();", "    backlight(1); g_dash_idle = 1;\n    ui_tick();\n    ui_return();"),
        ("keymon's operator loop stops kicking", "panel.inc.c",
         pn, code_mutant(pn, r"if\(io_rx_ready\(\)\)\{ \(void\)io_getc\(\); break; \}\s*(?P<x>console_loop_alive\(\);)", "",
                         scope=r"static void cmd_keymon\s*\(")),
        ("ledscan holds the bus for its walk again", "cmd_sys.inc.c",
         "    k_mutex_unlock(&g_bus);\n    for(int port=p0; port<=p1; port++){", "    for(int port=p0; port<=p1; port++){"),
        ("keymon's scan pass keeps the bus (per-pass unlock deleted)", "panel.inc.c",
         "        k_mutex_unlock(&g_bus);\n    }\n    k_mutex_lock(&g_bus);                     /* re-take dispatch()'s hold before returning to it */\n    puts_(\"keymon stopped.\\n\");",
         "    }\n    k_mutex_lock(&g_bus);                     /* re-take dispatch()'s hold before returning to it */\n    puts_(\"keymon stopped.\\n\");"),
        ("a break out of the locked keymon pass", "panel.inc.c",
         "        if(e!=enc){ enc=e; puts_(\"ENC=\");", "        if(e==99u) break;\n        if(e!=enc){ enc=e; puts_(\"ENC=\");"),
        ("keys map scans without the bus", "panel.inc.c",
         pn, code_mutant(pn, r"console_loop_alive\(\);\s*(?P<x>k_mutex_lock\(&g_bus\);)", "", scope=r"static void cmd_keys_map\s*\(")),
        ("btns holds the bus for its session again", "panel.inc.c",
         pn, code_mutant(pn, r"(?P<x>k_mutex_unlock\(&g_bus\);)\s*for\(;;\)\{", "", scope=r"static void cmd_btns\s*\(")),
        ("dash icons holds the bus again", "misc_cmds.inc.c",
         "        k_mutex_unlock(&g_bus);\n        while(!io_rx_ready()){", "        while(!io_rx_ready()){"),
        ("dash icons back to a bare wdt_kick", "misc_cmds.inc.c",
         "while(!io_rx_ready()){ console_loop_alive(); power_poll();", "while(!io_rx_ready()){ wdt_kick(); power_poll();"),
        ("ledscan's blink loop stops kicking", "cmd_sys.inc.c",
         "g_heartbeat++; console_loop_alive();", "g_heartbeat++;"),
        ("wdt_kick inside a wait", "sct.inc.c",
         "        if(g_rx_echo_hit){ g_rx_echo_polls = t; break; }",
         "        if(g_rx_echo_hit){ g_rx_echo_polls = t; break; }\n        wdt_kick();"),
        ("unclamped per-field budget", "arm_table.inc.c",
         "    uint16_t left = arm_budget_left();",
         "    uint16_t left = 60000u;"),
        ("pass-count echo wait", "sct.inc.c",
         "for(uint16_t t = 0; (uint32_t)(DWT_CYCCNT - t_start) < budget_cyc && !g_sct_dead; t++){",
         "for(uint16_t t = 0; t < max_ms && !g_sct_dead; t++){"),   # the dead-SCT exit
        ("vocoder budget below the load", "arm_table.inc.c",
         "#define ARM_ECHO_VOCODER_MS 2500u",
         "#define ARM_ECHO_VOCODER_MS 400u"),
        ("arm ceiling below the vocoder budget", "arm_table.inc.c",
         "#define ARM_TOTAL_MS   4000u",
         "#define ARM_TOTAL_MS   1500u"),
        ("naktest steps on a stale arm budget", "arm_table.inc.c",
         "            g_arm_t0 = g_boot_ms;",
         "            (void)0;"),
        ("inv4: hpi_wait_ready back to 300000 spins", "sct.inc.c",
         "    do { if(!(GD_IDR & HPI_RDY)) return 1; } while(!dwt_passed(t0, DWT_US(HPI_RDY_WAIT_US)));",
         "    for(uint32_t t=0;t<300000u;t++){ if(!(GD_IDR & HPI_RDY)) return 1; }"),
        ("inv4: LXTAL wait back to a pass count", "rtc_hop.inc.c",
         "    while(!(RCU_BDCTL&(1u<<1))){\n        if(dwt_passed(t0, RTC_LXTAL_WAIT_MS * CYCLES_PER_MS)) return 0;",
         "    uint32_t to=0; while(!(RCU_BDCTL&(1u<<1)) && ++to<3000000u){}\n    while(0){\n        if(dwt_passed(t0, RTC_LXTAL_WAIT_MS * CYCLES_PER_MS)) return 0;"),
        ("inv4: a volatile pacing spin in a console command", "misc_cmds.inc.c",
         "power_poll(); (void)wait_ms_or_key(50); }",   # the `dash icons` wait (the bare `dash` has no loop)
         "power_poll(); for(volatile uint32_t d=0; d<800000u; d++){ } }"),
        # the #else of a HYBRID block is the image: a spin there must be checked
        ("a pacing spin in the #else of an #ifdef HYBRID_ block", "misc_cmds.inc.c",
         "power_poll(); (void)wait_ms_or_key(50); }",
         "power_poll();\n#ifdef HYBRID_ZZ\n        (void)0;\n#else\n        for(volatile uint32_t d=0; d<800000u; d++){ }\n#endif\n        }"),
        # `#if !defined(HYBRID_*)` is the image too
        ("a pacing spin in an #if !defined(HYBRID_) block", "misc_cmds.inc.c",
         "power_poll(); (void)wait_ms_or_key(50); }",
         "power_poll();\n#if !defined(HYBRID_ZZ)\n        for(volatile uint32_t d=0; d<800000u; d++){ }\n#endif\n        }"),
    ]:
        d = tempfile.mkdtemp()
        try:
            for f in fwsrc.names():
                if f.endswith((".c", ".h")):
                    shutil.copy(fwsrc.path(f), d)
            p = os.path.join(d, fname)
            s = open(p, encoding="utf-8", errors="replace").read()
            if find not in s:
                print("  ?? selftest anchor missing for %r — cannot prove this one" % name)
                ok = False
                continue
            open(p, "w").write(s.replace(find, repl, 1))
            if check(d):
                print("  ✓ gate FIRES on: %s" % name)
            else:
                print("  ✗ gate MISSED: %s" % name)
                ok = False
        finally:
            shutil.rmtree(d, ignore_errors=True)
    return ok


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        print("check_wait_budgets selftest — reintroducing each fault:")
        sys.exit(0 if _selftest() else 1)
    problems = check()
    if problems:
        print("wait-budget gate: %d PROBLEM(S)\n" % len(problems))
        for e in problems:
            print("  ✗ " + e)
        sys.exit(1)
    print("wait-budget gate: no watchdog kicks inside blocking waits; arm wait clamped to ARM_TOTAL_MS; "
          "no count-bounded device waits (%d reviewed count loops allowed)" % len(COUNT_ALLOWED))

#!/usr/bin/env python3
"""check_pa_interlock — the PA runaway interlock must stay wired, raw, and derived.

This is the LAST line of defence against a stuck transmitter on a radio whose power rail is software-held — a wedged
MCU cannot be switched off — and whose hung loops keep kicking the IWDG, so the watchdog will not rescue it either. Its
failure mode is SILENT: delete one call from SysTick and everything still builds, still runs, still passes every other
test, and the protection is simply gone until the day it is needed.

WHAT IT CHECKS
  1. pa_supervisor_tick() is CALLED from the SysTick handler in kernel.inc.c — the whole design rests on it preempting
     a wedged foreground;
  2. that call sits ABOVE the `if(!k_started)` split, so it runs on BOTH the RTOS and the single-threaded ESC recovery
     path — the latter being precisely the mode the radio is in when things are already broken;
  3. PA_HOT_MAX_MS is DERIVED from the key-down cap (MP_PA_INTERLOCK_S, monparse.h), not a second magic number that can
     drift from the cap it is supposed to bound (R-B2);
  4. pa_force_off_raw() writes GPIO_BRR directly — no helper. The helpers emit capture records, and mon.h's own rule for
     that ring is "never from an ISR";
  5. the paproof escape clamp, and PA_HOT_MAX_MS itself, stay under STALL_RESET_MS — every one of those numbers DERIVED
     from source, never hardcoded here.
  6. A TRIP ENDS THE KEY. Dropping PE5/PE6 alone is not enough: DAC0 keeps its APC, the slot gate re-drives PE6+DAC0 on
     the next slot rise, and keydown_check (default cap == PA_HOT_MAX_MS) never fires because the ISR zeroes
     g_pa_hot_ms on the same tick. So the trip writes DAC0=0 and sets the sticky g_pa_tripped; dac0_apc (the single
     drive owner) refuses drive while it is set; slotgate_tick stands off; keydown_check runs rf_tx_off() on it BEFORE
     its armed-cap early return; rf_tx_off clears it.
  7. A REFUSED KEY IS A REFUSAL, NOT A WRITE FAULT. rf_tx_carrier and radio_over both ask the ONE predicate
     rf_tx_refusal(); rf_tx_carrier returns whether it keyed and un-keys (rf_tx_off) a refused RE-key; hw_apply runs its
     key-outcome check only on a key that was not refused (otherwise refusals are filed as E-0304). Also: an unlocked
     key whose drive was OWED is not filed again as E-0305; fm_over sends no WORK_MODE=TX after a refused key; a NEW key
     is refused while the power knob reads OFF (a new key clears the trip latch); dac0_apc tests the trip and writes DHR
     under PRIMASK.
  8. THE STOP KEY STILL REACHES AN OVER, AND NOTHING ELSE IS TAKEN FROM THE CONSOLE OUTSIDE A COMMAND (#166).
     io_abort_requested() is the one escape check of every TX loop. Outside a running console command (a PTT /
     `ptt sim` / echo-answer over keyed from the REPL's idle loop) it must not read the console a byte at a time:
     each byte it took was a byte of the operator's next command (whole lines and first bytes lost on the bench,
     a `hop clear` never run). There it only takes a STOP KEY, found anywhere in the queue by
     usb_cdc_rx_take_stop(io_is_stop), which moves the read index only when it finds one, so the teardown's bare
     ESC still ends the over. The command context is repl()'s g_io_in_cmd around dispatch(), cleared by the
     console's fault landing, and the console thread only. io_is_stop is the documented set (ESC, q, Q, ^C, ^D),
     and `usb` prints the held / stray counters that show the rule working.

Prove it: `--selftest` reintroduces each fault and requires a failure.
Order-only prerequisite of the build, like the other gates.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
def sources():
    out = {}
    for f in fwsrc.names():
        # every firmware C file (usb_cdc.c, st7735.c, ...), not the host tests
        if f.endswith((".inc.c", ".h")) or (f.endswith(".c") and not f.endswith("host.c")):   # main.c: hardfault_c
            with open(fwsrc.path(f), encoding="utf-8", errors="replace") as fh:
                out[f] = fh.read()
    return out


def _num(text, pat):
    m = re.search(pat, text)
    return int(m.group(1)) if m else None


def _strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def _systick_body(k):
    m = re.search(r"void\s+SysTick_Handler\s*\(void\)\s*\{", k)
    if not m:
        return None
    i = m.end() - 1
    depth = 0
    for j in range(i, len(k)):
        if k[j] == "{":
            depth += 1
        elif k[j] == "}":
            depth -= 1
            if depth == 0:
                return k[i:j + 1]
    return None


def check(src):
    bad = []
    k = src.get("kernel.inc.c", "")
    io = src.get("io.inc.c", "")
    dv = _strip_comments(src.get("devcheck.inc.c", ""))   # a comment quoting the clamp is not the clamp

    # Note: SCOPE TO THE HANDLER, AND STRIP COMMENTS FIRST. A whole-file search for "if(!k_started)" matches the COMMENT
    # that explains this very invariant, three lines ABOVE the call, and reports the correct code as broken. A guard is
    # code: it can encode the wrong invariant and reject good data, which is worse than no guard because it is believed.
    # Parse the SysTick handler body, without comments.
    body = _systick_body(k)
    if body is None:
        bad.append("SysTick_Handler not found in kernel.inc.c — cannot verify the interlock is wired.")
    else:
        code = _strip_comments(body)
        call = re.search(r"\bpa_supervisor_tick\(\);", code)
        if not call:
            bad.append("pa_supervisor_tick() is NOT called from SysTick_Handler — the PA runaway "
                       "interlock is DEAD. It builds, it runs, and the last line of defence against a "
                       "stuck transmitter is simply gone.")
        else:
            split = code.find("if(!k_started)")
            if split != -1 and call.start() > split:
                bad.append("pa_supervisor_tick() is called BELOW the `if(!k_started)` split, so it does "
                           "not run on the single-threaded ESC recovery path — the mode you are in "
                           "when things are already broken.")

    # the ceiling is defined in monparse.h, the firmware's ONLY hard duration limit (R-B2); defining it anywhere else
    # (io.inc.c, say) makes a second place a duration is decided.
    m = re.search(r"#define\s+PA_HOT_MAX_MS\s+(.+)", src.get("monparse.h", ""))
    if not m:
        bad.append("PA_HOT_MAX_MS is not defined in monparse.h — that is where the ONE duration "
                   "constant lives (MP_PA_INTERLOCK_S).")
    elif "MP_PA_INTERLOCK_S" not in m.group(1):
        bad.append("PA_HOT_MAX_MS no longer derives from MP_PA_INTERLOCK_S (%s) — a second magic "
                   "number that can drift from the one limit it exists to be." % m.group(1).strip())
    if re.search(r"^\s*#define\s+PA_HOT_MAX_MS", io, re.M):
        bad.append("io.inc.c re-defines PA_HOT_MAX_MS — it belongs in monparse.h only.")

    raw = re.search(r"pa_force_off_raw\(void\)\s*\{(.*?)\}", io, re.S)
    if not raw:
        bad.append("pa_force_off_raw() not found")
    elif "GPIO_BRR" not in raw.group(1):
        bad.append("pa_force_off_raw() no longer writes GPIO_BRR directly. It runs in an ISR: a helper "
                   "emits capture records, and mon.h's rule for that ring is \"never from an ISR\".")

    # Note: DERIVE, DO NOT HARDCODE. A gate that hardcodes what it could derive is a second source of truth wearing a
    # badge: a value read off a test assertion instead of the definition can be several times too small, and the gate
    # then checks the invariant against the wrong number and PASSES the configuration it was written to catch.
    keydown = _num(src.get("monparse.h", ""), r"#define\s+MP_PA_INTERLOCK_S\s+(\d+)")
    ms = re.search(r"#define\s+STALL_RESET_MS\s+\(\(MP_PA_INTERLOCK_S\s*\+\s*(\d+)u?\)\s*\*\s*1000u?\)", k)
    stall = None if (ms is None or keydown is None) else (keydown + int(ms.group(1))) * 1000
    if ms is None:
        bad.append("STALL_RESET_MS must DERIVE from MP_PA_INTERLOCK_S — both are safety ceilings and "
                   "they were briefly the same number (300000). Ordering by construction, not luck.")
    clamp = re.search(r"escape\s*>\s*\(PA_HOT_MAX_MS\s*\+\s*(\d+)u?\)", dv)
    if clamp is None:   # a clamp the gate cannot read is a FAILURE, never a silent pass
        bad.append("devcheck.inc.c: paproof's escape upper bound `escape > (PA_HOT_MAX_MS + N)` not found — re-anchor this gate")
    if keydown is None:
        bad.append("MP_PA_INTERLOCK_S not found in monparse.h — cannot derive the PA ceiling.")
    elif clamp and stall is not None:
        pa_hot = keydown * 1000
        cap = pa_hot + int(clamp.group(1))
        if cap >= stall:
            bad.append("paproof's escape can reach %d ms, at or past the %d ms stall RESET. The MCU "
                       "would reset mid-test and the RESET, not the interlock, would drop the pin — "
                       "a PASS proving the wrong mechanism." % (cap, stall))
        if pa_hot >= stall:
            bad.append("PA_HOT_MAX_MS (%d ms, from MP_PA_INTERLOCK_S=%d) is at or past the %d ms stall "
                       "reset, so the stall supervisor would always fire FIRST and the PA interlock "
                       "could never be what saves a stuck transmitter." % (pa_hot, keydown, stall))
    bad += _trip_checks(src)
    bad += _console_reader_checks(src)
    # hw_apply never substitutes a drive for apc == 0 (0 = no drive): a substitution would key `rf tx`'s documented
    # "0=off", and an uncalibrated pairing rung, at the user's Tx Power level
    eng = _strip_comments(src.get("engine.inc.c", ""))
    ha = eng[eng.find("static void hw_apply(const hw_target *t){"):][:1500]
    if "static void hw_apply" not in eng or re.search(r"t->apc\s*\?\s*t->apc\s*:", ha) or "uint32_t apc = t->apc;" not in ha:
        bad.append("hw_apply() substitutes a drive for apc == 0 (or no longer takes t->apc as given) — 0 must mean NO "
                   "drive; a caller that wants the cal passes rf_apc_cal(khz)")
    return bad


def _fn(blob, name):
    m = re.search(r"static\s+(?:inline\s+)?\w+\s+" + name + r"\s*\([^)]*\)\s*\{", blob)
    if not m:
        return None
    i = m.end() - 1; depth = 0
    for j in range(i, len(blob)):
        if blob[j] == "{": depth += 1
        elif blob[j] == "}":
            depth -= 1
            if depth == 0:
                return _strip_comments(blob[i:j + 1])
    return None


def _cfn(blob, name):
    """The body of a NON-static C function `<type> name(...) {` (usb_cdc.c's public API), comments stripped."""
    m = re.search(r"(?m)^\w[\w \t\*]*?\b" + name + r"\s*\((?:[^()]|\([^()]*\))*\)\s*\{", blob)   # one level of
    #   nested parentheses: a function-pointer parameter, `int (*is_stop)(int)`
    if not m:
        return None
    i = m.end() - 1; depth = 0
    for j in range(i, len(blob)):
        if blob[j] == "{": depth += 1
        elif blob[j] == "}":
            depth -= 1
            if depth == 0:
                return _strip_comments(blob[i:j + 1])
    return None


def _console_reader_checks(src):
    """Rule 8 (#166): outside a console command only a stop key is taken from the console, and it still ends the over."""
    bad = []
    io = src.get("io.inc.c", ""); mc = _strip_comments(src.get("main.c", "")); usb = src.get("usb_cdc.c", "")
    ab = _fn(io, "io_abort_requested") or ""
    if not ab:
        return ["io.inc.c: io_abort_requested() not found"]
    body = ab.strip()[1:].lstrip()
    if not body.startswith("keydown_check();"):
        bad.append("io_abort_requested() does not run keydown_check() first — the PA cap is enforced at this chokepoint")
    blk = re.search(r"if\(!io_cmd_context\(\)\)\{(.*?)\n    \}", ab, re.S)
    g1 = ab.find("io_getc(")
    if not blk:
        bad.append("io_abort_requested() has no `if(!io_cmd_context()){ ... }` branch — outside a command it reads the "
                   "console a byte at a time and takes the operator's next command (#166)")
    else:
        inner = blk.group(1)
        if "io_getc(" in inner or "uart_getc(" in inner:
            bad.append("io_abort_requested()'s outside-a-command branch reads the console (io_getc) — it may only take a "
                       "stop key through usb_cdc_rx_take_stop (#166)")
        if not re.search(r"if\(g_io_usb && usb_cdc_rx_take_stop\(io_is_stop\) >= 0\)\{[^}]*g_io_abort_latch = 1; return 1; \}", inner):
            bad.append("io_abort_requested()'s outside-a-command branch does not end the loop on a queued stop key "
                       "(usb_cdc_rx_take_stop(io_is_stop) -> latch + return 1): the teardown's ESC would no longer stop "
                       "a `ptt sim` over")
        if not re.search(r"return 0;\s*$", inner):
            bad.append("io_abort_requested()'s outside-a-command branch falls through to the byte read")
        if g1 >= 0 and g1 < blk.start():
            bad.append("io_abort_requested() reads the console before its outside-a-command branch")
    if not re.search(r"if\(io_is_stop\(c\)\)\{ g_io_abort_latch = 1; return 1; \}", ab):
        bad.append("io_abort_requested()'s in-command read does not stop on io_is_stop() — two stop-key sets")
    st = _fn(io, "io_is_stop") or ""
    keys = re.findall(r"c==(\d+|'.')", st)
    if sorted(keys) != sorted(["27", "'q'", "'Q'", "3", "4"]):
        bad.append("io_is_stop() is not exactly the documented stop keys ESC, q, Q, ^C, ^D (found %s)" % keys)
    cx = _fn(src.get("main.c", ""), "io_cmd_context") or ""
    if not re.search(r"return g_io_in_cmd && \(!k_started \|\| mon_fault_slot\(\) == 0\);", cx):
        bad.append("io_cmd_context() is not `a command is running AND this is the console thread (slot 0)` — another "
                   "thread's loop would read the console as if it were the command's")
    if not re.search(r"if \(_r==0\)\{ g_io_in_cmd = 1; dispatch\(argc,argv\); g_io_in_cmd = 0;", mc):
        bad.append("repl() does not bracket dispatch() with g_io_in_cmd = 1 / 0 — every command's own loops would lose "
                   "their console reads, or the idle loop would keep a command's")
    lo = _fn(src.get("main.c", ""), "mon_fault_land_owners") or ""
    ir = lo.find("if (!console) return;"); ic = lo.find("g_io_in_cmd = 0;")
    if ir < 0 or ic < ir:
        bad.append("the console fault landing (mon_fault_land_owners(1)) does not clear g_io_in_cmd — after a fault in a "
                   "command the idle loop's overs would read the console byte by byte again")
    ts = _cfn(usb, "usb_cdc_rx_take_stop") or ""
    if not ts:
        bad.append("usb_cdc.c: usb_cdc_rx_take_stop() not found")
    else:
        sets = [m.start() for m in re.finditer(r"\brx_t\s*=", ts)]
        hit = re.search(r"if \(is_stop\(c\)\)\{ rx_t = [^;]+; rx_clean = 0; usb_unlock\(_p\); return c; \}", ts)
        if len(sets) != 1 or not hit or not (hit.start() <= sets[0] < hit.end()):
            bad.append("usb_cdc_rx_take_stop() moves the read index other than past a stop byte it found — it would "
                       "take queued command bytes")
        if "usb_lock()" not in ts or not re.search(r"rx_clean = len;\s*usb_unlock\(_p\); return -1;\s*\}$", ts):
            bad.append("usb_cdc_rx_take_stop() does not scan under usb_lock and record the stop-free count when it "
                       "finds none")
        if not re.search(r"for \(uint16_t i = rx_clean; i < len; i\+\+\)", ts):
            bad.append("usb_cdc_rx_take_stop() does not resume from the stop-free count")
    gc = _cfn(usb, "usb_cdc_getc") or ""
    if "if (rx_clean) rx_clean--;" not in gc:
        bad.append("usb_cdc_getc() does not count the stop-free bytes down — the scan would skip bytes it never saw "
                   "(a stop key missed)")
    cu = _fn(src.get("misc_cmds.inc.c", ""), "cmd_usb") or ""
    if not re.search(r"putdec\(g_io_held\);", cu) or not re.search(r"putdec\(g_io_stray\);", cu):   # the COUNTS, as
        #   tokens: `g_io_held` is a substring of `g_io_held_ra`, the caller address printed beside it (R-C5)
        bad.append("`usb` does not print console-held / console-stray — the rule's own instrument (R-C2)")
    return bad


def _trip_checks(src):
    bad = []
    io = src.get("io.inc.c", ""); rf = src.get("rf.inc.c", "")
    sup = _fn(io, "pa_supervisor_tick")
    if sup is None:
        return ["pa_supervisor_tick() not found."]
    trip = sup[sup.find("pa_force_off_raw();"):]
    if "pa_force_off_raw();" not in sup or not re.search(r"g_pa_tripped\s*=\s*1u?;", trip):
        bad.append("the interlock trip no longer sets the sticky g_pa_tripped — the slot gate re-drives the PA.")
    if not re.search(r"REG\(0x40007408u?\)\s*=\s*0u?;", trip):
        bad.append("the interlock trip no longer zeroes DAC0 (0x40007408) — the drive stays on with the PA pins down.")
    pw = _fn(io, "power_supervisor_tick")
    if pw is None:
        bad.append("power_supervisor_tick() not found.")
    else:
        n = len(re.findall(r"pa_force_off_raw\(\);\s*(?:/\*.*?\*/\s*)*REG\(0x40007408u?\)\s*=\s*0u?;\s*g_pa_tripped\s*=\s*1u?;", pw, re.S))
        if n < 2:
            bad.append("a power-off stage drops PE5/PE6 without DAC0 = 0 + g_pa_tripped — the slot gate re-drives "
                       "the PA until the key unwinds (%d of 2 stages do it)" % n)
    dac = _fn(rf, "dac0_apc")
    if dac is None or not re.search(r"if\s*\(\s*g_pa_tripped\s*\)\s*c\s*=\s*0u?;", dac):
        bad.append("dac0_apc() (the single drive owner) does not refuse drive while g_pa_tripped.")
    sg = _fn(rf, "slotgate_tick")
    if sg is None or not re.search(r"if\s*\([^)]*g_pa_tripped[^)]*\)\s*return;", sg):
        bad.append("slotgate_tick() does not stand off on g_pa_tripped — EXTI0 re-keys PE6 every slot.")
    kc = _fn(rf, "keydown_check")
    if kc is None:
        bad.append("keydown_check() not found.")
    else:
        t = re.search(r"if\s*\(\s*g_pa_tripped\s*&&\s*g_tx_active\s*\)\s*\{[^}]*rf_tx_off\(\);", kc)
        a = kc.find("if(!g_keydown_armed) return;")
        if not t or a == -1 or t.start() > a:
            bad.append("keydown_check() does not finish a tripped key (rf_tx_off) BEFORE its armed-cap early "
                       "return — at the default cap it never fires (the ISR zeroed g_pa_hot_ms).")
    kc2 = _fn(rf, "rf_tx_carrier")
    # and only AFTER the refusal: a refused new key keys nothing and must not wipe the latch
    _clr = re.search(r"if\s*\(\s*!g_tx_active\s*\)\s*g_pa_tripped\s*=\s*0u?;", kc2 or "")
    _ref = (kc2 or "").find("rf_tx_refusal(")
    if kc2 is not None and (not _clr or _ref < 0 or _clr.start() < _ref):
        bad.append("rf_tx_carrier() clears g_pa_tripped BEFORE rf_tx_refusal — a refused new key wipes the latch.")
    if kc2 is None or not re.search(r"if\s*\(\s*!g_tx_active\s*\)\s*g_pa_tripped\s*=\s*0u?;", kc2):
        bad.append("rf_tx_carrier() does not clear a stale g_pa_tripped on a NEW key — a trip with no key in "
                   "progress (paproof) would leave dac0_apc refusing drive on every later key (a dead transmitter).")
    off = _fn(rf, "rf_tx_off")
    if off is None or not re.search(r"g_pa_tripped\s*=\s*0u?;", off):
        bad.append("rf_tx_off() never clears g_pa_tripped — every later key would be refused drive.")
    # a fault raised INSIDE an ISR must drop the PA and reset — not land in fault_landing, which resumes the interrupted
    # handler and longjmps onto a thread stack, leaving SysTick (and pa_supervisor_tick) blocked for good.
    hf = None
    mainc = _strip_comments(src.get("main.c", ""))
    mh = re.search(r"\bvoid\s+hardfault_c\s*\([^)]*\)\s*\{", mainc)     # not static: the naked handler branches to it
    if mh:
        d = 0
        for j in range(mh.end() - 1, len(mainc)):
            d += (mainc[j] == "{") - (mainc[j] == "}")
            if d == 0:
                hf = mainc[mh.end() - 1:j + 1]; break
    if not hf:
        bad.append("hardfault_c() not found in main.c — cannot verify the ISR-fault path.")
    else:
        m = re.search(r"if\s*\(\s*frame\[7\]\s*&\s*0x1FFu?\s*\)\s*\{(.*?)\}", hf, re.S)
        if not m or m.start() > hf.find("fault_landing"):
            bad.append("hardfault_c() does not branch on the stacked IPSR (frame[7] & 0x1FF) BEFORE pointing the PC at "
                       "fault_landing — a fault in an ISR resumes the handler and longjmps to a thread stack; SysTick stops.")
        else:
            body = m.group(1)
            for need, why in (("0x40007408", "zero DAC0"), ("gpio_clr(4, 5)", "drop PE5 (ext PA)"),
                              ("mcu_soft_reset", "reset")):
                if need not in body:
                    bad.append("hardfault_c()'s ISR-fault path does not %s." % why)
    # PRIMASK is not stacked: fault_landing must unmask interrupts before taking a landing pad, or a fault inside a
    # cpsid section leaves SysTick (pa_supervisor_tick, the PA interlock) and PendSV dead until the IWDG.
    fl = re.search(r"static\s+void\s+fault_landing\s*\(void\)\s*\{(.*?)\n\}", mainc, re.S)
    if not fl or "cpsie i" not in fl.group(1) or fl.group(1).find("cpsie i") > fl.group(1).find("mon_longjmp"):
        bad.append("fault_landing() does not unmask interrupts (cpsie i) before mon_longjmp — a fault inside a cpsid "
                   "section lands with SysTick (the PA interlock) masked for good.")
    # rule 7: the refused key
    tc = _fn(rf, "rf_tx_carrier")
    if tc is None or "rf_tx_refusal(" not in tc or not re.search(r"if\s*\(\s*g_tx_active\s*\)\s*rf_tx_off\(\);", tc):
        bad.append("rf_tx_carrier() does not ask rf_tx_refusal() and un-key a refused RE-key (rf_tx_off) — a "
                   "refused hop left PE5/tx_on/the old channel up with DAC0 at 0.")
    for fn, blob in (("mode_fm.inc.c", "radio_over"),):
        rb = _fn(_strip_comments(src.get(fn, "")), blob)
        if rb is None or "rf_tx_refusal(" not in rb:
            bad.append("radio_over() does not refuse the press via rf_tx_refusal() — the over runs on unkeyed.")
    md = _strip_comments(src.get("mode_dmr.inc.c", ""))
    for kf in ("dmr_drv_tx_key", "dmr_data_key"):
        kb = _fn(md, kf)
        g = kb.find("if(!g_tx_active){ g_txk_refused++; return; }") if kb else -1
        if kb is None or g < 0 or g > kb.find("slotgate_arm("):
            bad.append("%s() goes on to arm the slot gate / TX arm after a REFUSED key — an over runs unkeyed." % kf)
    eng = _strip_comments(src.get("engine.inc.c", ""))
    ha = _fn(eng, "hw_apply")
    if ha is None or not re.search(r"keyed\s*=\s*rf_tx_carrier\(", ha) or not re.search(r"if\s*\(\s*keyed\s*&&\s*g_hw_ack_check\s*\)", ha):
        bad.append("hw_apply() checks the key outcome of a REFUSED key — it files the refusal as E-0304.")
    # rule 7: the owed drive, fm_over, the power knob, dac0_apc under PRIMASK
    if ha is None or not re.search(r"else\s+if\s*\(\s*!g_hop_drive_owed\s*\)\s*fault_note\(\s*E_TX_NOCARRIER", ha):
        bad.append("hw_apply() files E-0305 for an unlocked key whose drive rf_tx_carrier OWED (E-0303 ctx 4 "
                   "already filed) — one key-up counted twice.")
    fo = _fn(_strip_comments(src.get("mode_fm.inc.c", "")), "fm_over_impl")
    if fo is None:
        bad.append("fm_over_impl() not found")
    else:
        k = fo.find("hw_apply(&ht);"); r = fo.find("if(!g_tx_active){ g_txk_refused++;"); w = fo.find("hw_set(F_WORKMODE, 0x02)")
        if k < 0 or r < 0 or w < 0 or not (k < r < w):
            bad.append("fm_over_impl() sends WORK_MODE=TX after a REFUSED key (no `if(!g_tx_active)` between the "
                       "key and the WM2) — the refusal then reads as 'PA INTERLOCK'.")
    rt = _fn(rf, "rf_tx_refusal")
    if rt is None or not re.search(r"new_key\s*&&\s*g_pwr_off_ms\s*>=\s*PWR_OFF_DEBOUNCE_MS\s*\)\s*return\s+E_TX_PWROFF", rt):
        bad.append("rf_tx_refusal() does not refuse a NEW key while the power knob reads OFF — the new key "
                   "clears g_pa_tripped and keys inside the power-down window.")
    da = _fn(rf, "dac0_apc")
    if da is None or "cpsid i" not in da or da.find("cpsid i") > da.find("if(g_pa_tripped)") \
            or da.rfind("msr primask") < da.find("DAC0_DHR ="):
        bad.append("dac0_apc() does not test g_pa_tripped and write DAC0_DHR under PRIMASK — an interlock "
                   "trip between the two leaves DAC0 driven.")
    # an alias is recognised in ANY spelling the write sites are: 0X/UL/cast/parenthesised, a raw volatile pointer of
    #   either width, or the DAC BASE plus a register offset (e.g. `#define DAC0_OUT REG(0X40007408UL)` would make every
    #   write through DAC0_OUT invisible to a narrower pattern).
    _A = r"\(?\s*(?:\(\s*\w+\s*\)\s*)?0[xX]400074(?:08|0[Cc]|10|20|24|28)[uUlL]*\s*\)?"
    _P = r"\(?\s*\*\s*\(\s*(?:volatile\s+)?uint(?:32|16)_t\s*\*\s*\)\s*%s\s*\)?" % _A
    dac_base = {m.group(1) for s0 in src.values() for m in re.finditer(
        r"^\s*#define\s+(\w+)\s+\(?\s*(?:\(\s*\w+\s*\)\s*)?0[xX]40007400[uUlL]*\s*\)?\s*$", s0, re.M)}
    _B = (r"\(?\s*(?:%s)\s*\+\s*0[xX](?:0?8|0?[Cc]|10|20|24|28)[uUlL]*\s*\)?" % "|".join(sorted(dac_base))) if dac_base else None
    _alias_rhs = r"REG\(\s*%s\s*\)|%s" % (_A, _P) + ((r"|REG\(\s*%s\s*\)" % _B) if _B else "")
    dac0_aliases = {"DAC0_DHR"} | {m.group(1) for s0 in src.values() for m in re.finditer(
        r"^\s*#define\s+(\w+)\s+(?:%s)\s*$" % _alias_rhs, s0, re.M)}
    # DAC0 is the PA drive: a raw nonzero write bypasses dac0_apc (trip latch, Turbo/bench caps). No exception: every
    # raw DAC0 write outside dac0_apc is refused.
    for f, s0 in src.items():
        sc = _strip_comments(s0)
        # EVERY register that drives DAC0, not R12DH alone: DAC0_L12DH (+0x0C), DAC0_R8DH (+0x10) and the concurrent
        # DACC_R12DH/L12DH/R8DH (+0x20/24/28) all load DAC0's output; and any #define alias of one (DAC0_DHR). Any
        # spelling of the address (0X, UL, a cast) and a raw pointer to it; the dac0_apc exemption is by POSITION (the
        # write lies inside dac0_apc's own body), not by "the same text also appears in it"
        A = r"\(?\s*(?:\(\s*\w+\s*\)\s*)?0[xX]400074(?:08|0[Cc]|10|20|24|28)[uUlL]*\s*\)?"
        lvals = r"REG\(\s*%s\s*\)|\*\s*\(\s*(?:volatile\s+)?uint(?:32|16)_t\s*\*\s*\)\s*%s" % (A, A)   # 16-bit too
        if _B: lvals += r"|REG\(\s*%s\s*\)" % _B                                                   # base + offset
        da_body = _fn(sc, "dac0_apc") if f == "rf.inc.c" else None
        da_at = sc.find(da_body) if da_body else -1
        for m in re.finditer(r"(?:%s|\b(?:%s)\b)\s*([|&^]?=)(?!=)\s*([^;]+);"
                             % (lvals, "|".join(sorted(dac0_aliases))), sc):
            op, val = m.group(1), m.group(2).strip()
            if op == "&=" or (op == "=" and re.fullmatch(r"(?:\(\s*\w+\s*\)\s*)?(?:0[xX]0+|0)[uUlL]*", val)):
                continue                                    # a zero, or a mask that can only lower the drive
            if da_at >= 0 and da_at <= m.start() < da_at + len(da_body):
                continue
            bad.append("%s writes DAC0 (the PA drive) raw (`%s`) outside dac0_apc — it "
                       "bypasses the trip latch and the caps." % (f, " ".join(m.group(0).split())[:60]))
    # the fault landing pad longjmps past every inner unlock: it must release EVERY firmware mutex the faulting context
    # holds (derived from the declarations, so a new mutex is caught), not g_bus alone.
    mx = sorted({m for f, s0 in src.items() if f.endswith(".inc.c")
                 for m in re.findall(r"^static\s+k_mutex\s+(g_\w+)\s*;", _strip_comments(s0), re.M)})
    rb = _fn(_strip_comments(src.get("main.c", "")), "mon_fault_release_bus")
    # membership of the held[] LIST, not "&name anywhere in the body": the landing also compares held[i] == &g_nvs_lock
    # (to forget the store index), and that comparison would hide the lock's removal from the list (R-C5).
    hl = re.search(r"held\[\]\s*=\s*\{([^}]*)\}", rb or "")
    listed = set(re.findall(r"&\s*(g_\w+)", hl.group(1))) if hl else set()
    miss = [m for m in mx if m not in listed]
    if not mx or miss:
        bad.append("mon_fault_release_bus() does not release %s — a fault inside it leaks the lock and the other "
                   "thread spins on it holding g_bus (wedge until the stall reset)." % (", ".join(miss) or "any mutex"))
    # rf_tx_carrier refuses a KEYED re-key while the trip latch is set, before anything re-keys
    tc = _fn(_strip_comments(src.get("rf.inc.c", "")), "rf_tx_carrier")
    g_ = tc.find("if(g_tx_active && g_pa_tripped){ rf_tx_off(); g_keydown_tripped = 1u; return 0; }") if tc else -1
    if g_ < 0 or g_ > tc.find("pin_pe5_ext_pa(1)") or g_ > tc.find("rf_tune(khz)"):
        bad.append("rf_tx_carrier() re-keys a TRIPPED key (latch set, still keyed) — PE5/PE6/tx_on come back up "
                   "and g_pa_hot_ms restarts from 0: a fresh interlock window on a key the interlock just ended.")
    # ...and a trip that lands INSIDE the body (rf_tune's settle, the relock wait, the ramp — every rf_msdelay runs
    #   keydown_check) ends the key there: the generation rf_tx_off bumps is re-checked before tx_on, before PE6 and
    #   before PE5. Without it the body re-raises everything and dac0_apc's re-arm clears g_keydown_tripped.
    rfc = _strip_comments(src.get("rf.inc.c", ""))
    ofn = _fn(rfc, "rf_tx_off") or ""
    if not re.search(r"\bg_tx_off_gen\+\+;", ofn):
        bad.append("rf_tx_off() no longer bumps g_tx_off_gen — a key in progress cannot see it was tripped.")
    if tc:
        snap = tc.find("const uint32_t offgen0 = g_tx_off_gen;")
        chk = [m.start() for m in re.finditer(r"if\(RFK_TRIPPED\(\)\) RFK_ABORT\(\);", tc)]
        txon = tc.find("at1846_write(0x30, (uint16_t)(txbw | 0x0006u));")
        pe6 = tc.find("pin_pe6_antenna(1)"); pe5 = tc.find("pin_pe5_ext_pa(1)")
        def before(x): return any(snap < c < x for c in chk)
        if snap < 0 or not (before(txon) and any(tc.find("g_key_relock_ms = ") < c < pe6 for c in chk)
                            and any(pe6 < c < pe5 for c in chk)):
            bad.append("rf_tx_carrier() does not re-check for a trip (RFK_TRIPPED) before tx_on, before PE6 and before "
                       "PE5 — a trip inside the body is undone and the key runs on with a fresh 300 s window.")
        if not re.search(r"#define RFK_TRIPPED\(\) \(g_tx_off_gen != offgen0 \|\| g_pa_tripped\)", src.get("rf.inc.c", "")) or \
           not re.search(r"#define RFK_ABORT\(\)\s+do \{ rf_tx_off\(\); g_keydown_tripped = 1u;", src.get("rf.inc.c", "")):
            bad.append("RFK_TRIPPED / RFK_ABORT no longer test the generation + latch and end the key visibly.")
    # EVERY fault landing trips the rule-6 way (DAC0 = 0 + the sticky latch), through ONE helper: a landing that drops
    # PE5/PE6 alone (t_service / t_idle) lets the slot gate re-drive PE6 + DAC0 under the console's key.
    io = _strip_comments(src.get("io.inc.c", ""))
    fl = _fn(io, "pa_fault_land")
    if not fl or not re.search(r"pa_force_off_raw\(\);\s*REG\(0x40007408u\) = 0u; g_pa_tripped = 1u;", fl):
        bad.append("pa_fault_land() no longer drops PE5/PE6, zeroes DAC0 AND sets g_pa_tripped — a fault landing leaves "
                   "the drive up for the slot gate to restore.")
    # the landing disarms the TDMA slot gate too (nothing re-driven), and the ordinary disarm never re-drives a TRIPPED
    #   key's antenna/DAC0
    if not fl or not re.search(r"g_pa_tripped = 1u;.*?\bslotgate_disarm_fault\(\);", fl, re.S):
        bad.append("pa_fault_land() leaves the TDMA slot gate armed — the next FM / `rf tx` key is chopped by "
                   "slotgate_tick (PE6/DAC0 on PD0 edges).")
    sdf = _fn(rfc, "slotgate_disarm_fault") or ""
    if not re.search(r"EXTI_INTEN &= ~1u;", sdf) or not re.search(r"g_slotgate_armed = 0;", sdf) or \
       re.search(r"pin_pe6_antenna\(1\)|dac0_apc\([^0]", sdf):
        bad.append("slotgate_disarm_fault() must mask EXTI0, clear g_slotgate_armed and re-drive NOTHING.")
    sd = _fn(rfc, "slotgate_disarm") or ""
    if not re.search(r"if\(g_tx_active && !g_pa_tripped\)\{ pin_pc4_rx_frontend\(0\); pin_pe6_antenna\(1\);", sd):
        bad.append("slotgate_disarm() re-drives PE6/DAC0 on a TRIPPED key (no g_pa_tripped test).")
    for f, s0 in sorted(src.items()):
        sc = _strip_comments(s0)
        for m in re.finditer(r"mon_setjmp\(g_fault_jmp\[[^\]]*\]\)\s*!=\s*0\s*\)\s*\{([^}]*)\}", sc):
            if "pa_fault_land();" not in m.group(1):
                bad.append("%s: a fault landing (`mon_setjmp(...) != 0`) does not call pa_fault_land() — PE5/PE6 down "
                           "alone leaves DAC0 driven and the slot gate re-keys PE6." % f)
    # a command that pauses the tick pauses the interlock with it: each such site is preceded (in its own function,
    # before the pause) by tick_pause_refused(), which refuses while PE5 or DAC0 is driven
    for f, s0 in sorted(src.items()):
        sc = _strip_comments(s0)
        for m in re.finditer(r"SYSTICK_CTRL\s*=\s*SYSTICK_CSR_POLL\s*;", sc):
            prev = sc.rfind("SYSTICK_CSR_POLL", 0, m.start())          # each site needs ITS OWN refusal: two in one function
            head = sc[max(sc.rfind("\nstatic ", 0, m.start()), prev, 0):m.start()]
            if "tick_pause_refused()" not in head:
                bad.append("%s:~%d pauses the tick (the PA interlock) with no tick_pause_refused() first — a live PA "
                           "runs unguarded for the whole transfer" % (f, sc.count("\n", 0, m.start()) + 1))
    # `dfu go` installs with interrupts off (cpsid, seconds, then reset): the same refusal first
    dc = _strip_comments(src.get("dfu.inc.c", ""))
    for m in re.finditer(r"\bramfunc_dfu_install\s*\((?!\s*uint32_t)", dc):            # the CALL, not the definition
        head = dc[max(dc.rfind('streq(s,"go")', 0, m.start()), 0):m.start()]
        if 'streq(s,"go")' not in dc[:m.start()] or "tick_pause_refused()" not in head:
            bad.append("dfu.inc.c:~%d installs with interrupts off and no tick_pause_refused() first — a live PA runs "
                       "unguarded through the erase + copy" % (dc.count("\n", 0, m.start()) + 1))
    # every fault landing clears the RF guard flags it may have unwound past
    lo = _fn(_strip_comments(src.get("main.c", "")), "mon_fault_land_owners") or ""
    i_ret = lo.find("if (!console) return;")
    i_g = lo.find("if (!k_started || g_bus.owner == k_current) { g_pllwd_busy = 0u; g_pllwd_tuning = 0u; g_tune_from_tx = 0u; }")
    # g_call_from_rx is cleared where the faulting context's g_call_mx is released (it is set only under that lock), in
    #   BOTH release functions — not by every landing (a t_service landing would clear the console's live flag)
    mcs = _strip_comments(src.get("main.c", ""))
    rel = [(_fn(mcs, n) or "") for n in ("mon_fault_release_aux", "mon_fault_release_bus")]
    if not all(re.search(r"if \(held\[i\]->owner == k_current\) \{\s*if \(held\[i\] == &g_call_mx\) g_call_from_rx = 0;", r) for r in rel) \
            or "g_call_from_rx" in lo:
        bad.append("main.c: g_call_from_rx is not cleared with the faulting context's g_call_mx (both release "
                   "functions), or a landing clears it for every thread — a later timeout END is marked after-eoc and dropped")
    if i_g < 0 or (i_ret >= 0 and i_g > i_ret):
        bad.append("main.c: a fault landing leaves g_pllwd_busy / g_pllwd_tuning / g_tune_from_tx set (or clears them "
                   "without owning g_bus — another thread's live repair) — the PLL watchdog is dead for good, or loses its guard")
    # a tick-PAUSED wait is a DWT deadline (and feeds the IWDG), never an iteration count: a 3,000,000-poll byte-wait
    #   bound is seconds, unfed, with the PA interlock stopped
    for f in ("sct.inc.c", "dfu.inc.c"):
        tc = _strip_comments(src.get(f, ""))
        for m in re.finditer(r"SYSTICK_CTRL\s*=\s*SYSTICK_CSR_POLL;", tc):
            _e = re.compile(r"SYSTICK_CTRL\s*=\s*stk\s*;").search(tc, m.end())   # any spelling (dfu writes `=stk;`)
            end = _e.start() if _e else -1
            region = tc[m.end(): end if end > 0 else m.end() + 4000]
            # any spelling: ++to / to++, > or >=, decimal or hex, any suffix
            if re.search(r"(?:\+\+\w+|\b\w+\+\+)\s*>=?\s*(?:0[xX][0-9a-fA-F]{4,}|\d{5,})[uUlL]*\s*\)", region):
                bad.append("%s:~%d a tick-paused wait is bounded by an iteration count, not a DWT deadline — it runs "
                           "unfed for an unknown time with the PA interlock stopped" % (f, tc.count("\n", 0, m.start()) + 1))
            # ...and every byte wait in it FEEDS the IWDG: only wdt_kick_now() does with the tick paused (`dfu recv`
            #   waits up to 2.5 s per byte)
            for w in re.finditer(r"while\s*\(\s*!io_rx_ready\(\)\s*\)\s*(\{)?", region):
                if w.group(1):
                    i, d = w.end(), 1
                    while i < len(region) and d:
                        d += {"{": 1, "}": -1}.get(region[i], 0); i += 1
                else:                                           # an unbraced single-statement body
                    i = region.find(";", w.end()) + 1
                if "wdt_kick_now()" not in region[w.end():i] and "sct_paused_rx_wait()" not in region[w.end():i]:
                    bad.append("%s:~%d a tick-paused byte wait does not feed the IWDG (wdt_kick_now)"
                               % (f, tc.count("\n", 0, m.end() + w.start()) + 1))
    sw = _fn(_strip_comments(src.get("sct.inc.c", "")), "sct_paused_rx_wait") or ""
    if "wdt_kick_now()" not in sw or not re.search(r"\(DWT_CYCCNT - t0\) / CYCLES_PER_MS\) >= SCT_PAUSED_RX_MS", sw):
        bad.append("sct.inc.c: sct_paused_rx_wait() is not a fed DWT deadline")
    # every keyed hold loop ends on a trip or a refused key (rf_tx_timed, hop tx), as the sustains do
    rt = _fn(_strip_comments(src.get("rf.inc.c", "")), "rf_tx_timed") or ""
    hp = _strip_comments(src.get("rtc_hop.inc.c", ""))
    if not re.search(r"if\(g_keydown_tripped \|\| g_pa_tripped \|\| !g_tx_active\)\{[^}]*break; \}", rt) \
            or not re.search(r"int tripped = \(g_keydown_tripped \|\| g_pa_tripped \|\| !g_tx_active\);.*?if\(tripped\)\{[^}]*break; \}", hp, re.S):
        bad.append("rf_tx_timed / `hop tx` keep holding after a trip or a refused key — the loop drives a transmitter "
                   "already forced off (hop tx re-keys and clears the latch)")
    # the console fault landing puts a paused tick back (and the raw-console flag down)
    if not re.search(r"pa_fault_land\(\);\s*if\(!\(SYSTICK_CTRL & SYSTICK_TICKINT\)\) SYSTICK_CTRL = SYSTICK_CSR_RUN;\s*g_io_raw = 0;",
                     _strip_comments(src.get("main.c", ""))):
        bad.append("main.c: the console fault landing does not restore a paused SysTick — a fault inside a tick-paused "
                   "command leaves the PA interlock stopped for good")
    # every fault landing ends the ownership flags the fault unwound past, BEFORE it releases the bus
    mc = _strip_comments(src.get("main.c", ""))
    lo = _fn(mc, "mon_fault_land_owners")
    if not lo or not re.search(r"if \(!k_started \|\| g_bus\.owner == k_current\) g_ctlb_keying = 0;", lo) \
            or "g_radio_cmd_owns = 0;" not in lo or not re.search(r"if \(g_listen_enc_held\) \{\s*g_listen_enc_held = 0u;", lo):
        bad.append("main.c: mon_fault_land_owners() does not end g_ctlb_keying / g_radio_cmd_owns / the listen's held "
                   "encryption — a fault leaves boot-arm, bandplan keying and the operator's Encryption stuck")
    if not re.search(r"mon_fault_land_owners\(1\);\s*mon_fault_release_bus\(\);", mc):
        bad.append("main.c: the console fault landing does not call mon_fault_land_owners(1) before releasing the bus")
    rc_ = _strip_comments(src.get("rtos.inc.c", ""))
    nl = len(re.findall(r"mon_setjmp\(g_fault_jmp\[s\]\) != 0\)\{ pa_fault_land\(\);", rc_))
    no = len(re.findall(r"mon_setjmp\(g_fault_jmp\[s\]\) != 0\)\{ pa_fault_land\(\); mon_fault_land_owners\(0\); mon_fault_release_bus\(\);", rc_))
    if nl == 0 or nl != no:
        bad.append("rtos.inc.c: %d of %d thread fault landings end the ownership flags (mon_fault_land_owners(0))" % (no, nl))
    # the PTT lockout is cleared ONLY by a release seen by the poll (`if(!ptt){ ... g_ptt_lockout = 0;`): `ptt arm` /
    #   `ptt invert` clearing it would key a held, stuck or polarity-flipped PTT with no press
    for f, t in src.items():
        tc = _strip_comments(t)
        # every spelling of zero: 0, 0u, 0x0, (uint8_t)0, false — `\b` after a bare 0 misses `0u`
        for m in re.finditer(r"\bg_ptt_lockout\s*=\s*(?:\(\s*\w+\s*\)\s*)*(?:(?:0[xX]0+|0)[uUlL]*\b|false\b)", tc):
            head = tc[max(0, m.start() - 320):m.start()]
            # ...and only on a DEBOUNCED release (3 consecutive released polls)
            if not (f == "main.c" and re.search(r"if\(!ptt\)\{\s*if\(!g_ptt_boot_seen\)\{ g_ptt_boot_seen = 1; \}\s*"
                                                r"#ifndef PTT_FAULT_ONE_SAMPLE_RELEASE[^\n]*\n\s*if\(g_ptt_rel >= PTT_RELEASE_POLLS\)\s*#endif\s*$", head)
                    and re.search(r"if\(ptt_pressed\(\)\)\{ if\(ptt_db<3u\) ptt_db\+\+; g_ptt_rel=0; \} else \{ ptt_db=0; if\(g_ptt_rel<PTT_RELEASE_POLLS\) g_ptt_rel\+\+; \}", tc)):
                bad.append("%s:~%d clears the PTT lockout outside the release branch — a held or polarity-flipped PTT keys "
                           "with no press" % (f, tc.count("\n", 0, m.start()) + 1))
    # the lockout / interlock state a fault or a re-enable leaves behind
    lo2 = _fn(_strip_comments(src.get("main.c", "")), "mon_fault_land_owners") or ""
    if not re.search(r"if \(!console\) return;\s*(?:if \(!g_tx_active\) g_tx_voice_enc = 0xFFu;\s*)?g_ptt_lockout = 1;", lo2):
        bad.append("main.c: the console fault landing does not set the PTT lockout — a fault inside a front-panel over "
                   "unwound past `if(!released) g_ptt_lockout = 1`, and a held/stuck PTT re-keys 10 ms later")
    # EVERY lockout set zeroes the release count: a stale count of 3 would let one released sample clear a lockout set
    #   by `ptt on` / `ptt arm` / `ptt invert` / a landing
    for f, t in src.items():
        tc = _strip_comments(t)
        # every non-zero spelling (1, 1U, 0x1, (uint8_t)1, true, |= ...), as for the zero side; only the variable's OWN
        #   declaration (type then the name, nothing else on the line before it) is exempt. ANY write — an expression
        #   (`= !released;`, `= released ? 0 : 1;`), a compound op, ++/-- (prefix `++g_ptt_lockout;` and postfix) — not
        #   only a literal or an identifier: anything that is not a literal zero is a set
        for m in re.finditer(r"(?:(?:\+\+|--)\s*\bg_ptt_lockout\b|\bg_ptt_lockout\s*(?:(?:\|=|\+=|-=|\^=|&=)|=(?!=)|\+\+|--))[^;]*;", tc):
            ls = tc.rfind("\n", 0, m.start()) + 1
            if re.fullmatch(r"\s*(?:static\s+|volatile\s+)*uint8_t\s+", tc[ls:m.start()]):
                continue                                             # the declaration's initialiser (boot = locked out)
            if re.match(r"\bg_ptt_lockout\s*=\s*(?:\(\s*\w+\s*\)\s*)*(?:0[xX]0+|0|false)[uUlL]*\s*;", tc[m.start():m.end()]):
                continue                                             # a clear (the U7-1 rule judges those)
            if not re.match(r"\s*g_ptt_rel\s*=\s*0u?\s*;", tc[m.end():m.end() + 24]):
                bad.append("%s:~%d sets the PTT lockout without zeroing g_ptt_rel — one released sample clears it"
                           % (f, tc.count("\n", 0, m.start()) + 1))
    # the overs' end-on-release tests use the lockout's own count, and the poll starts every press afresh after an over
    #   (ptt_db and g_ptt_rel zeroed) — a 2-sample over release under a 3-sample lockout would re-key a stuck PTT
    mfm = _strip_comments(src.get("mode_fm.inc.c", "")); mdm = _strip_comments(src.get("mode_dmr.inc.c", ""))
    mcm = _strip_comments(src.get("main.c", ""))
    if not re.search(r"if\(\+\+rel >= PTT_RELEASE_POLLS\)\{ by_release = 1; break; \}", mfm) \
            or not re.search(r"if\(\+\+tx_rel_n >= PTT_RELEASE_POLLS\)\{", mdm) \
            or not re.search(r"#define PTT_RELEASE_POLLS 3u", mcm) \
            or not re.search(r"if\(!released\)\{[^}]*\}\s*(?:#ifndef PTT_FAULT_STALE_DEBOUNCE[^\n]*\n\s*)?ptt_db = released \? 0u : 3u; g_ptt_rel = 0; ptt_last = released \? 0u : 1u;", mcm):
        bad.append("main.c / mode_fm / mode_dmr: an over ends on fewer released samples than the lockout needs, or the "
                   "poll keeps its press debounce across an over — a stuck / crosstalking PTT re-keys for ever")
    # the walkie needs a release before its first press, hands the front panel a lockout on exit, sleeps its release
    #   wait with the bus RELEASED, and keys the live channel
    if not re.search(r"if\(!g_rx_ptt_armed\)\{\s*if\(ptt_pressed\(\)\) g_rx_ptt_rel = 0; else if\(\+\+g_rx_ptt_rel >= PTT_RELEASE_POLLS\)", mdm) \
            or not re.search(r"g_rx_ptt_n = 0; g_rx_ptt_rel = 0; g_rx_ptt_armed = 0;", mdm) \
            or not re.search(r"g_ptt_lockout = 1; g_ptt_rel = 0;\s*puts_\(\"\\n  walkie: \"\)", mdm) \
            or not re.search(r"if\(rel < PTT_RELEASE_POLLS\)\{ if\(k_started\)\{ k_mutex_unlock\(&g_bus\); k_delay\(10\); k_mutex_lock\(&g_bus\); \}", mdm) \
            or not re.search(r"tx\.khz = g_cur_khz; tx\.cc = \(uint8_t\)\(g_dmr_cc & 0x0f\);\s*(?:#endif\s*)?tx\.hold_ms = clamp_keydown\(txsecs\)", mdm) \
            or not re.search(r"engine_ctx tx = c; tx\.hold_ms = clamp_keydown\(secs\) \* 1000u;\s*(?:#ifndef WALK_FAULT_START_CHANNEL[^\n]*\n\s*)?"
                             r"tx\.khz = g_cur_khz; tx\.cc = \(uint8_t\)\(g_dmr_cc & 0x0f\);", mdm):   # walkone too
        bad.append("mode_dmr.inc.c: the walkie keys with a stuck PTT at its start, leaves the front panel "
                   "unlocked on exit, sleeps holding g_bus, or keys the channel its listen started on")
    # `dmr2 ber`'s keyed hold ends on a trip and polls the PLL
    if not re.search(r"if\(io_abort_requested\(\) \|\| io_abort_latched\(\)\) break;\s*(?:#ifndef BER_FAULT_HOLD_IGNORES_TRIP[^\n]*\n\s*)?"
                     r"if\(g_keydown_tripped \|\| g_pa_tripped \|\| !g_tx_active\)\{[^}]*\bbreak; \}\s*"
                     r"if\(hw_tot_expired\(\)\)\{[^}]*\bbreak; \}\s*"                      # the TOT too
                     r"pll_watchdog_tx_tick\(\);\s*(?:/\*(?:[^*]|\*(?!/))*\*/\s*)?"
                     r"if\(g_hop_drive_owed && \(uint32_t\)\(\(DWT_CYCCNT - repay\) / CYCLES_PER_MS\) >= 1u\)\{\s*"   # S16-6 paced
                     r"repay = DWT_CYCCNT; if\(rf_pll_locked\(\)\) \(void\)pll_repay_owed\(\); \}\s*(?:#endif\s*)?"   # S15-1
                     r"if\(elapsed_ms_step\(&last, &elapsed\) >= c\.hold_ms\) break;", mdm) \
            or not re.search(r"g_dmr_keyed = elapsed;[^;]*;[^;]*;[^;]*;\s*if\(g_hop_drive_owed\) puts_\(\"  Warning: the drive was held", mdm):
        bad.append("mode_dmr.inc.c: `dmr2 ber`'s keyed hold ignores the cap / interlock (holds g_bus deaf, reports a keyed "
                   "time that never happened), never polls the PLL, ignores the TOT (S15-2), or never repays / reports an owed drive (S15-1)")
    # txlast's PA-hot witness is judged since the KEY (a capped over is un-keyed inside its hold)
    mdm16 = _strip_comments(src.get("mode_dmr.inc.c", ""))
    rf16 = _strip_comments(src.get("rf.inc.c", ""))
    if not re.search(r"const uint32_t _pahot_seq0 = g_pahot_seq_key;", mdm16) \
            or not re.search(r"static void dmr_drv_tx_key\(const engine_ctx \*c\)\{\s*g_pahot_seq_key = g_pahot_seq;", mdm16) \
            or not re.search(r"if\(!g_tx_active\)\{ g_pahot_t0 = g_boot_ms;[^}]*g_pahot_seq_key = g_pahot_seq; \}", rf16) \
            or not re.search(r"static int rf_tx_carrier\(uint32_t khz, uint32_t apc, int narrow\)\{\s*(?:#ifndef[^\n]*\n\s*)?"
                             r"if\(!g_tx_active\) g_pahot_seq_key = g_pahot_seq;\s*(?:#endif\s*)?\{ uint16_t why = rf_tx_refusal", rf16):
        bad.append("`hw txlast` judges the PA-hot window from the un-key, not the key — every over a trip / cap / TOT "
                   "ended reports PA-hot 0 (a key that 'never happened')")
    # `rf tx` ends on the opt-in TOT
    rfs = _strip_comments(src.get("rf.inc.c", ""))
    if not re.search(r"how = 2; break; \}\s*(?:#ifndef RFTX_FAULT_IGNORES_TOT[^\n]*\n\s*)?if\(hw_tot_expired\(\)\)\{[^}]*how = 2; break; \}", rfs):
        bad.append("rf.inc.c rf_tx_timed: `rf tx` ignores the opt-in TOT (hw_apply armed it; only the interlock ends the key)")
    # `hw txlisten pa=1` / `hw ambecap pa=1` keyed holds end on a trip / refusal (+ TOT) and poll the PLL
    eng = _strip_comments(src.get("engine.inc.c", ""))
    if not re.search(r"if\(pa\)\{ if\(g_keydown_tripped \|\| g_pa_tripped \|\| !g_tx_active\)\{[^}]*\bbreak; \}\s*"
                     r"if\(hw_tot_expired\(\)\)\{[^}]*\bbreak; \}\s*pll_watchdog_tx_tick\(\); \}\s*(?:#endif\s*)?"
                     r"k_mutex_lock\(&g_bus\); sct_wait_drain\(\"txlisten\"", eng) \
            or not re.search(r"if\(pa && !hw_tot_check\(\)\) break;\s*(?:#ifndef AMB_FAULT_HOLD_UNGUARDED[^\n]*\n\s*)?"
                             r"if\(pa\)\{ if\(g_pa_tripped \|\| !g_tx_active\)\{[^}]*\bbreak; \}\s*pll_watchdog_tx_tick\(\); \}", eng):
        bad.append("engine.inc.c: `hw txlisten` / `hw ambecap` with pa=1 hold the PA up to 300 s without ending on a trip / "
                   "refused key (or the TOT) or polling the PLL — an undriven or unlocked carrier scored as a keyed capture")
    # the console walkie releases and presses on the button's count (R-U1)
    if not re.search(r"while\(rel < PTT_RELEASE_POLLS && [^\n]*\n\s*if\(ptt_pressed\(\)\) rel = 0; else rel\+\+;", mdm) \
            or re.search(r"while\(ptt_pressed\(\) &&", mdm) \
            or not re.search(r"if\(\+\+g_rx_ptt_n >= PTT_RELEASE_POLLS\)", mdm):
        bad.append("mode_dmr.inc.c: the walkie's release / press is not the button's PTT_RELEASE_POLLS debounce — one "
                   "stray released sample of a stuck PA10 ends the wait and the next capped over keys, for ever")
    if not re.search(r'streq\(argv\[1\],"on"\)\)\{ g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0; \}', _strip_comments(src.get("main.c", ""))):
        bad.append("main.c: `ptt on` re-enables the button with the lockout clear — a held PTT keys with no press")
    pf = _fn(_strip_comments(src.get("io.inc.c", "")), "pa_fault_land") or ""
    if "g_keydown_killing = 0u;" not in pf:
        bad.append("io.inc.c: pa_fault_land() leaves g_keydown_killing set — a fault inside keydown_check's un-key "
                   "disables the key-down cap and the interlock finish for good")
    kc2 = _fn(_strip_comments(src.get("rf.inc.c", "")), "keydown_check") or ""
    if not re.search(r"g_keydown_trips\+\+;\s*rf_tx_off\(\);\s*g_keydown_killing = 0u;\s*g_keydown_tripped = 1u;", kc2):
        bad.append("rf.inc.c: the key-down cap sets g_keydown_tripped before rf_tx_off — a slot-gate dac0_apc in the "
                   "window re-arms the cap and clears it")
    # a trip that ends the key is visible to the holding loops (hw_tot_check, the sustains)
    kc = _fn(_strip_comments(src.get("rf.inc.c", "")), "keydown_check")
    if not kc or not re.search(r"if\(g_pa_tripped && g_tx_active\)\{[^}]*rf_tx_off\(\);[^}]*g_keydown_tripped = 1u;", kc):
        bad.append("keydown_check ends a tripped key without g_keydown_tripped — the loops keep pumping voice into the "
                   "un-keyed transmitter")
    # the console landing: PA off raw, side locks released, THEN rf_tx_off under g_bus, then the bus
    mc = _strip_comments(src.get("main.c", ""))
    land = mc[mc.find("if (_r==0){ g_io_in_cmd = 1; dispatch(argc,argv);"):]
    land = land[:land.find("<recovered from fault")] if "<recovered from fault" in land else ""
    order = ["pa_fault_land();", "mon_fault_release_aux();", "k_mutex_lock(&g_bus);", "rf_tx_off();",
             "mon_fault_release_bus();"]
    pos = [land.find(t) for t in order]
    if not land or any(p_ < 0 for p_ in pos) or pos != sorted(pos):
        bad.append("the console fault landing does not run PA-off-raw -> release side locks -> lock g_bus -> "
                   "rf_tx_off -> release the bus, in that order: its AT1846S writes interleave with the service thread "
                   "(found: %s)" % ", ".join("%s@%d" % (t, p_) for t, p_ in zip(order, pos)))
    # a trip on a hold requested AT the limit is "hold reached", not E_PA_RUNAWAY — and ONLY then: the ISR snapshots the
    #   hold flag at the trip, the report branches on that snapshot, a key that ENDS clears the flag (inside the
    #   g_tx_active branch, so an un-keyed cleanup cannot), and paproof's deliberate wedge clears it (its pass IS an
    #   E_PA_RUNAWAY)
    if not re.search(r"g_pa_trips\+\+;\s*g_pa_trip_at_hold = g_hold_at_limit;", trip):
        bad.append("the interlock trip does not snapshot g_hold_at_limit — a later un-key reclassifies the trip.")
    dv = _strip_comments(src.get("devcheck.inc.c", ""))
    ptr = _fn(dv, "pa_trip_report") or ""
    br = ptr.find("if(g_pa_trip_at_hold)"); fn_ = ptr.find("fault_note(E_PA_RUNAWAY")
    if br < 0 or fn_ < 0 or br > fn_ or not re.search(r"if\(g_pa_trip_at_hold\)\{ g_pa_hold_reached\+\+;[^}]*return; \}", ptr):
        bad.append("pa_trip_report files every trip as E_PA_RUNAWAY — a hold asked for at the limit is the hold reached.")
    off = _fn(_strip_comments(rf), "rf_tx_off") or ""
    if not re.search(r"if\(g_tx_active\)\{[^}]*g_hold_at_limit = 0u;", off) or len(re.findall(r"\bg_hold_at_limit\b", off)) != 1:
        bad.append("rf_tx_off does not clear g_hold_at_limit when a key ends — a later runaway inherits 'hold reached'.")
    pp = dv[dv.find("uint32_t trips0 = g_pa_trips;"):]
    if not re.match(r"uint32_t trips0 = g_pa_trips;\s*g_hold_at_limit = 0u;", pp):
        bad.append("paproof does not clear g_hold_at_limit — a stale flag would classify its wedge as 'hold reached'.")
    if not re.search(r"static uint32_t clamp_keydown\(uint32_t secs\)\{ return mp_clamp_keydown\(hold_note_limit\(secs\)\); \}", _strip_comments(io)):
        bad.append("clamp_keydown no longer records whether the hold reached the limit.")
    # dmr_over resets this over's release witness before ANY refusal returns
    do = _fn(_strip_comments(src.get("mode_dmr.inc.c", "")), "dmr_over")
    if do is None:
        bad.append("dmr_over() not found")
    else:
        r0 = do.find("g_dmr_tx_end_release = 0;"); ret = do.find("return")
        if r0 < 0 or (0 <= ret < r0):
            bad.append("dmr_over() returns (a refusal) before resetting g_dmr_tx_end_release — a refused press "
                       "returns the previous over's 'released' and the button lockout never latches.")
    # dmr2 ber arms the modulator only after a key that was NOT refused
    cd = _fn(_strip_comments(src.get("mode_dmr.inc.c", "")), "cmd_dmr2")
    if cd is not None:
        a = cd.find("run_table(dmr_ber_arm);"); k = cd.rfind("hw_apply(&tx);", 0, a if a > 0 else 0)
        r = cd.find("if(!g_tx_active){ g_txk_refused++;", k if k > 0 else 0)
        if a < 0 or k < 0 or not (k < r < a):
            bad.append("`dmr2 ber` arms the modulator after a REFUSED key (no `if(!g_tx_active)` between hw_apply "
                       "and run_table(dmr_ber_arm)).")
    return bad


def selftest():
    src = sources()
    if check(src):
        print("selftest: the CURRENT tree already fails:")
        for b in check(src):
            print("   " + b)
        return 1
    rc = 0
    cases = []

    a = dict(src)
    a["kernel.inc.c"] = a["kernel.inc.c"].replace("    pa_supervisor_tick();", "    /* removed */", 1)
    cases.append(("the SysTick call deleted", a))

    b = dict(src)
    b["monparse.h"] = re.sub(r"#define\s+PA_HOT_MAX_MS\s+.+", "#define PA_HOT_MAX_MS 45000u",
                             b["monparse.h"], count=1)
    cases.append(("PA_HOT_MAX_MS turned into a magic number", b))

    c = dict(src)
    c["io.inc.c"] = c["io.inc.c"].replace("GPIO_BRR(GPIO_BASE(4)) = (1u << 5) | (1u << 6);",
                                          "pin_pe5_ext_pa(0);", 1)
    cases.append(("pa_force_off_raw switched to an ISR-unsafe helper", c))

    d = dict(src)
    # must actually CROSS the stall reset under the real numbers (300 s ceiling, 360 s reset).
    d["devcheck.inc.c"] = d["devcheck.inc.c"].replace("PA_HOT_MAX_MS + 30000u",
                                                      "PA_HOT_MAX_MS + 200000u", 1)
    cases.append(("the escape allowed past the stall reset", d))

    e = dict(src)
    e["monparse.h"] = re.sub(r"(#define\s+MP_PA_INTERLOCK_S\s+)\d+", r"\g<1>400",
                             e["monparse.h"], count=1)
    e["kernel.inc.c"] = re.sub(r"#define\s+STALL_RESET_MS\s+.+", "#define STALL_RESET_MS 300000u",
                               e["kernel.inc.c"], count=1)
    cases.append(("the interlock raised until the PA ceiling passes a fixed stall reset", e))

    from gateproof import code_mutant              # code-anchored mutants (comments never anchor an injection)

    def mutc(name, f, rx, repl, **kw):
        """A mutant built from a CODE match (gateproof.code_mutant), so no comment wording anchors it."""
        m = dict(src)
        m[f] = code_mutant(m[f], rx, repl, **kw); cases.append((name, m))

    def mut(name, f, old, new):
        m = dict(src)
        if old is None:                     # append a construct the gate must reject
            m[f] = m[f] + new; cases.append((name, m)); return
        assert old in m[f], "SELFTEST BROKEN: %r not in %s" % (old, f)
        m[f] = m[f].replace(old, new, 1); cases.append((name, m))
    mut("the trip does not snapshot the hold flag", "io.inc.c", "            g_pa_trip_at_hold = g_hold_at_limit;", "")
    mut("every trip filed as a runaway", "devcheck.inc.c", "    if(g_pa_trip_at_hold){ g_pa_hold_reached++;", "    if(0){ g_pa_hold_reached++;")
    mut("the hold-reached branch falls through to the fault", "devcheck.inc.c",
        'ui_notify(UI_INFO, "TX HOLD REACHED"); return; }', 'ui_notify(UI_INFO, "TX HOLD REACHED"); }')
    mut("the flag survives the un-key", "rf.inc.c", "                     g_hold_at_limit = 0u;   /*", "                     /*")
    mut("the flag cleared by an un-keyed cleanup too", "rf.inc.c",
        "    g_tx_off_gen++;", "    g_hold_at_limit = 0u; g_tx_off_gen++;")
    mut("paproof keeps a stale hold flag", "devcheck.inc.c", "    g_hold_at_limit = 0u;", "")
    mut("the clamp stops noting the limit", "io.inc.c", "return mp_clamp_keydown(hold_note_limit(secs));", "return mp_clamp_keydown(secs);")
    mut("trip does not latch g_pa_tripped", "io.inc.c", "g_pa_tripped = 1u;", "")
    mut("trip leaves DAC0 driven", "io.inc.c", "REG(0x40007408u) = 0u;", "")
    mut("dac0_apc ignores the trip", "rf.inc.c", "if(g_pa_tripped) c = 0u;", "")
    mut("power-off stage 1 back to PE5/PE6 only", "io.inc.c",
        "            REG(0x40007408u) = 0u; g_pa_tripped = 1u;\n        } else if", "        } else if")
    mut("power-off stage 2 back to PE5/PE6 only", "io.inc.c",
        "            pa_force_off_raw();\n            REG(0x40007408u) = 0u; g_pa_tripped = 1u;\n            REG(0x40011014u)",
        "            pa_force_off_raw();\n            REG(0x40011014u)")
    mut("slot gate ignores the trip", "rf.inc.c", "!g_slotgate_armed || !g_tx_active || g_pa_tripped) return;", "!g_slotgate_armed || !g_tx_active) return;")
    mut("keydown_check does not finish a tripped key", "rf.inc.c", "if(g_pa_tripped && g_tx_active){", "if(0){")
    mut("a new key keeps a stale trip latch", "rf.inc.c", "if(!g_tx_active) g_pa_tripped = 0u;", "")
    mut("the latch is cleared before the refusal", "rf.inc.c",
        "    { uint16_t why = rf_tx_refusal(khz, !g_tx_active);", "    if(!g_tx_active) g_pa_tripped = 0u;\n    { uint16_t why = rf_tx_refusal(khz, !g_tx_active);")
    mut("rf_tx_off never clears the trip", "rf.inc.c", "g_pa_tripped = 0u;                                  /*", "/*")
    mut("ISR fault lands in fault_landing", "main.c", "if (frame[7] & 0x1FFu) {", "if (0) {")
    mut("hw_apply substitutes the cal for apc 0 again", "engine.inc.c", "uint32_t apc = t->apc;",
        "uint32_t apc = t->apc ? t->apc : rf_apc_cal(khz);")
    mut("fault_landing keeps PRIMASK=1", "main.c", '    __asm__ volatile("cpsie i" ::: "memory");\n    int s = mon_fault_slot();',
        "    int s = mon_fault_slot();")
    mut("ISR fault leaves the ext PA enabled", "main.c", "gpio_clr(4, 5); gpio_clr(4, 6);", "gpio_clr(4, 6);")

    mut("the service landing drops PE5/PE6 only", "rtos.inc.c",
        "pa_fault_land(); mon_fault_land_owners(0); mon_fault_release_bus(); g_fault_svc++;", "pa_force_off_raw(); mon_fault_land_owners(0); mon_fault_release_bus(); g_fault_svc++;")
    mut("the idle landing drops PE5/PE6 only", "rtos.inc.c",
        "pa_fault_land(); mon_fault_land_owners(0); mon_fault_release_bus(); }", "pa_force_off_raw(); mon_fault_land_owners(0); mon_fault_release_bus(); }")
    mutc("the landing helper forgets the latch", "io.inc.c", r"g_pa_tripped = 1u;", "",
         scope=r"static inline void pa_fault_land\s*\(")
    mut("sct wflash pauses the tick with the PA live", "sct.inc.c",
        "        f[0]=0x94; f[1]=(uint8_t)(addr>>16); f[2]=(uint8_t)(addr>>8); f[3]=(uint8_t)addr; f[4]=(uint8_t)n;\n        if(tick_pause_refused()) return;",
        "        f[0]=0x94; f[1]=(uint8_t)(addr>>16); f[2]=(uint8_t)(addr>>8); f[3]=(uint8_t)addr; f[4]=(uint8_t)n;")
    mut("a fault in a tick-paused command leaves the tick paused", "main.c",
        "                   if(!(SYSTICK_CTRL & SYSTICK_TICKINT)) SYSTICK_CTRL = SYSTICK_CSR_RUN;\n", "")
    mut("the console landing leaves the listen's ownership", "main.c",
        "                   mon_fault_land_owners(1);", "")
    mut("the service landing leaves a control over keying", "rtos.inc.c",
        "pa_fault_land(); mon_fault_land_owners(0); mon_fault_release_bus(); g_fault_svc++;", "pa_fault_land(); mon_fault_release_bus(); g_fault_svc++;")
    mut("the landing forgets the held encryption", "main.c",
        "        g_listen_enc_held = 0u;\n        if (call_enc_owned()) call_enc_adopt_saved(g_listen_enc_save", "        if (call_enc_owned()) call_enc_adopt_saved(g_listen_enc_save")
    mut("ptt arm clears the lockout", "main.c",
        "            g_ptt_key_tx=1; g_ptt_lockout=1;", "            g_ptt_key_tx=1; g_ptt_lockout=0;")
    mut("ptt invert clears the lockout", "main.c",
        "g_ptt_invert^=1; g_ptt_lockout=1; g_ptt_rel=0; }", "g_ptt_invert^=1; g_ptt_lockout=0; g_ptt_rel=0; }")
    mut("wflash back to an iteration bound (was dlraw, retired)", "sct.inc.c",
        "        while(got<n){\n            if(!sct_paused_rx_wait()){ timeout=1; break; }",
        "        while(got<n){\n            uint32_t to=0; while(!io_rx_ready()){ usb_cdc_poll(); if(++to>3000000u){ timeout=1; break; } }")
    mut("the paused wait unfed", "sct.inc.c",
        "usb_cdc_poll(); console_loop_alive(); wdt_kick_now();", "usb_cdc_poll(); console_loop_alive();")
    mut("an unbraced unfed byte wait in the paused dfu region", "dfu.inc.c",
        "                uint32_t t0 = DWT_CYCCNT;\n                while(!io_rx_ready()){",
        "                uint32_t t0 = DWT_CYCCNT;\n                while(!io_rx_ready()) usb_cdc_poll();\n                while(!io_rx_ready()){")
    mutc("the dfu byte wait unfed", "dfu.inc.c",
         r"usb_cdc_poll\(\);\s*(?P<x>wdt_kick_now\(\);)\s*if\(\(uint32_t\)\(\(DWT_CYCCNT - t0\) / CYCLES_PER_MS\) >= DFU_RX_MS\)", "")
    mut("one released sample clears the lockout", "main.c",
        "                    if(g_ptt_rel >= PTT_RELEASE_POLLS)\n#endif", "#endif")
    mut("ptt arm leaves a stale release count", "main.c",
        "            g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0;", "            g_ptt_key_tx=1; g_ptt_lockout=1;")
    mut("a lockout set spelled 1U with no release reset", "main.c",
        "            g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0;", "            g_ptt_key_tx=1; g_ptt_lockout=1U;")
    mut("a lockout set as an expression with no release reset", "main.c",
        "if(!released){ g_ptt_lockout = 1; g_ptt_rel = 0; g_fp_lock_set++; }", "g_ptt_lockout = !released; if(!released) g_fp_lock_set++;")
    mut("a set after a uint8_t local on the same line", "main.c",
        "            g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0;", "            uint8_t zzw = g_ptt_lockout; (void)zzw; g_ptt_key_tx=1; g_ptt_lockout=1;")
    mut("the FM over ends on 2 released samples", "mode_fm.inc.c",
        "if(++rel >= PTT_RELEASE_POLLS){", "if(++rel >= 2){")
    mut("the DMR over ends on 2 released samples", "mode_dmr.inc.c",
        "if(++tx_rel_n >= PTT_RELEASE_POLLS){", "if(++tx_rel_n >= 2){")
    mut("the walkie keys without a release first", "mode_dmr.inc.c",
        "    if(!g_rx_ptt_armed){\n", "    if(0){\n")
    mut("the walkie exits with no lockout", "mode_dmr.inc.c",
        "            g_ptt_lockout = 1; g_ptt_rel = 0;\n            puts_(\"\\n  walkie: \");", "            puts_(\"\\n  walkie: \");")
    mut("the walkie sleeps holding the bus", "mode_dmr.inc.c",
        "if(k_started){ k_mutex_unlock(&g_bus); k_delay(10); k_mutex_lock(&g_bus); } else k_delay(10);", "k_delay(10);")
    mut("the walkie keys the listen's start channel", "mode_dmr.inc.c",
        "                tx.khz = g_cur_khz; tx.cc = (uint8_t)(g_dmr_cc & 0x0f);\n", "")
    mut("dmr2 ber's hold ignores the trip", "mode_dmr.inc.c",
        "              if(g_keydown_tripped || g_pa_tripped || !g_tx_active){ g_keydown_tripped = 0u; puts_(\"  Warning: PA INTERLOCK / cap (un-keyed)\\n\"); break; }\n", "")
    mut("dmr2 ber's hold never polls the PLL", "mode_dmr.inc.c",
        "              pll_watchdog_tx_tick();", "")
    mut("txlast's PA-hot judged from the un-key", "mode_dmr.inc.c",
        "    const uint32_t _pahot_seq0 = g_pahot_seq_key;", "    const uint32_t _pahot_seq0 = g_pahot_seq;")
    mut("a refused (data) key never stamps its baseline", "rf.inc.c",
        "    if(!g_tx_active) g_pahot_seq_key = g_pahot_seq;\n#endif\n    { uint16_t why", "#endif\n    { uint16_t why")
    mut("the key-up never stamps the over's baseline", "rf.inc.c",
        " g_pahot_offhits = 0; g_pahot_seq_key = g_pahot_seq; }", " g_pahot_offhits = 0; }")
    mut("rf tx ignores the TOT", "rf.inc.c",
        "        if(hw_tot_expired()){ puts_(\"  Warning: TOT expired (un-keyed)\\n\"); how = 2; break; }\n", "")
    mut("hw txlisten's keyed hold unguarded", "engine.inc.c",
        "            if(pa){ if(g_keydown_tripped || g_pa_tripped || !g_tx_active){", "            if(0){ if(g_keydown_tripped || g_pa_tripped || !g_tx_active){")
    mut("hw ambecap's keyed hold never polls the PLL", "engine.inc.c",
        "            if(pa){ if(g_pa_tripped || !g_tx_active){ puts_(\"  Warning: PA INTERLOCK / refused (un-keyed)\\n\"); break; }\n                    pll_watchdog_tx_tick(); }",
        "            if(pa){ if(g_pa_tripped || !g_tx_active){ puts_(\"  Warning: PA INTERLOCK / refused (un-keyed)\\n\"); break; } }")
    mut("dmr2 ber's hold ignores the TOT", "mode_dmr.inc.c",
        "              if(hw_tot_expired()){ puts_(\"  Warning: TOT expired (un-keyed)\\n\"); break; }\n", "")
    mut("dmr2 ber never repays the owed drive", "mode_dmr.inc.c",
        "                  repay = DWT_CYCCNT; if(rf_pll_locked()) (void)pll_repay_owed(); }", "                  repay = DWT_CYCCNT; }")
    mut("dmr2 ber's repay check unpaced (an I2C read every spin)", "mode_dmr.inc.c",
        "if(g_hop_drive_owed && (uint32_t)((DWT_CYCCNT - repay) / CYCLES_PER_MS) >= 1u){", "if(g_hop_drive_owed){")
    mut("dmr2 ber hides an unrepaid drive", "mode_dmr.inc.c",
        "          if(g_hop_drive_owed) puts_(\"  Warning: the drive was held (PLL unlocked) and never repaid — NO carrier for part of this key\\n\"); }",
        "          }")
    mut("walkone keys the command's start channel", "mode_dmr.inc.c",
        "            tx.khz = g_cur_khz; tx.cc = (uint8_t)(g_dmr_cc & 0x0f);\n#endif\n", "#endif\n")
    mut("the walkie release back to one sample", "mode_dmr.inc.c",
        "                  while(rel < PTT_RELEASE_POLLS && !io_abort_requested() && !io_abort_latched()){\n                      if(ptt_pressed()) rel = 0; else rel++;",
        "                  while(ptt_pressed() && !io_abort_requested() && !io_abort_latched()){\n                      rel++;")
    mut("the walkie press back to 2 polls", "mode_dmr.inc.c",
        "if(++g_rx_ptt_n >= PTT_RELEASE_POLLS)", "if(++g_rx_ptt_n >= 2)")
    mut("the press debounce survives the over", "main.c",
        "                    ptt_db = released ? 0u : 3u; g_ptt_rel = 0; ptt_last = released ? 0u : 1u;", "")
    mut("the clear leaves a false RELEASED edge", "main.c",
        "ptt_db = released ? 0u : 3u; g_ptt_rel = 0; ptt_last = released ? 0u : 1u;", "ptt_db = released ? 0u : 3u; g_ptt_rel = 0; ptt_last = 0u;")
    mut("ptt_db zeroed under a held PTT (false RELEASED + 2nd press)", "main.c",
        "ptt_db = released ? 0u : 3u; g_ptt_rel = 0;", "ptt_db = 0; g_ptt_rel = 0;")
    mut("the landing leaves a stale release count", "main.c",
        "    g_ptt_lockout = 1; g_ptt_rel = 0;\n", "    g_ptt_lockout = 1;\n")
    mut("a t_idle landing clears the service's repair guard", "main.c",
        "    if (!k_started || g_bus.owner == k_current) { g_pllwd_busy = 0u;", "    { g_pllwd_busy = 0u;")
    mut("every landing clears g_call_from_rx", "main.c",
        "    if (!k_started || g_bus.owner == k_current) { g_pllwd_busy = 0u;", "    g_call_from_rx = 0; if (!k_started || g_bus.owner == k_current) { g_pllwd_busy = 0u;")
    mut("the landing leaves g_call_from_rx set", "main.c",
        "            if (held[i] == &g_call_mx) g_call_from_rx = 0;", "")
    mut("the landing leaves the PLL watchdog busy", "main.c",
        "    if (!k_started || g_bus.owner == k_current) { g_pllwd_busy = 0u; g_pllwd_tuning = 0u; g_tune_from_tx = 0u; }\n", "")
    mut("rf tx holds through a trip", "rf.inc.c",
        "        if(g_keydown_tripped || g_pa_tripped || !g_tx_active){ g_keydown_tripped = 0u; puts_(\"  Warning: PA INTERLOCK / refused (un-keyed)\\n\"); how = 2; break; }\n", "")
    mut("hop tx re-keys after a trip", "rtc_hop.inc.c",
        "            if(tripped){ g_keydown_tripped = 0u;", "            if(0){ g_keydown_tripped = 0u;")
    mut("ptt arm clears the lockout as 0u", "main.c",
        "            g_ptt_key_tx=1; g_ptt_lockout=1;", "            g_ptt_key_tx=1; g_ptt_lockout=0u;")
    mut("wflash bound spelled to++ >= hex (was dlraw, retired)", "sct.inc.c",
        "        while(got<n){\n            if(!sct_paused_rx_wait()){ timeout=1; break; }",
        "        while(got<n){\n            uint32_t to=0; while(!io_rx_ready()){ usb_cdc_poll(); if(to++ >= 0x2DC6C0u){ timeout=1; break; } }")
    mut("the landing leaves the lockout clear", "main.c", "    g_ptt_lockout = 1; g_ptt_rel = 0;\n    g_radio_cmd_owns = 0;", "    g_radio_cmd_owns = 0;")
    mut("a prefix ++ sets the lockout without g_ptt_rel", "main.c",
        "{ g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0; }",
        "{ g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0; ++g_ptt_lockout; }")
    mut("ptt on without the lockout", "main.c", "{ g_ptt_key_tx=1; g_ptt_lockout=1; g_ptt_rel=0; }", "{ g_ptt_key_tx=1; }")
    mut("the landing keeps keydown_killing", "io.inc.c", "    g_keydown_killing = 0u;", "")
    mut("tripped set before the un-key", "rf.inc.c",
        "    g_keydown_trips++;\n    rf_tx_off();", "    g_keydown_trips++;  g_keydown_tripped = 1u;\n    rf_tx_off();")
    mut("dfu go installs with the PA live", "dfu.inc.c",
        "        if(tick_pause_refused()) return;\n        puts_(\"INSTALLING", "        puts_(\"INSTALLING")
    mutc("dfu recv pauses the tick with the PA live", "dfu.inc.c",
         r"(?P<x>if\(tick_pause_refused\(\)\) return;)\s*g_io_raw = 1;", "")
    mut("a raw DAC0 write in misc_cmds.inc.c (once the selftest's file)", "misc_cmds.inc.c", None,
        "\nstatic void zz_gx1(void){ REG(0x40007408u) = 0x0555u; }\n")
    mut("a 0X/UL alias written raw", "rf.inc.c", None,
        "\n#define ZZ_DAC0_OUT REG(0X40007408UL)\nstatic void zz_gx2a(void){ ZZ_DAC0_OUT = 0x800u; }\n")
    mut("a 16-bit pointer write", "rf.inc.c", None,
        "\nstatic void zz_gx2b(void){ *(volatile uint16_t *)0x40007408u = 0x800u; }\n")
    mut("base + offset", "rf.inc.c", None,
        "\n#define ZZ_DAC_BASE 0x40007400u\nstatic void zz_gx2c(void){ REG(ZZ_DAC_BASE + 0x08u) = 0x800u; }\n")
    mut("rf_tx_off no longer marks the generation", "rf.inc.c",
        "    g_tx_off_gen++;", "")
    mutc("no trip check before PE5", "rf.inc.c",
         r"(?P<x>if\(RFK_TRIPPED\(\)\) RFK_ABORT\(\);)\s*pin_pe5_ext_pa\(1\);", "")
    # the before-PE6 check is anchored on the relock-time store, and proven here.
    mutc("no trip check before PE6 (after the relock wait)", "rf.inc.c",
         r"g_key_relock_max = g_key_relock_ms;\s*\}\s*(?P<x>if\(RFK_TRIPPED\(\)\) RFK_ABORT\(\);)", "")
    mutc("no trip check before tx_on", "rf.inc.c",
         r"(?P<x>if\(RFK_TRIPPED\(\)\) RFK_ABORT\(\);)\s*at1846_write\(0x30, \(uint16_t\)\(txbw \| 0x0006u\)\);", "")
    mut("the abort hides the trip from the loops", "rf.inc.c",
        "do { rf_tx_off(); g_keydown_tripped = 1u; g_key_aborted++;", "do { rf_tx_off(); g_key_aborted++;")
    mut("the landing leaves the slot gate armed", "io.inc.c", "    slotgate_disarm_fault();", "")
    mut("the disarm re-drives a tripped key", "rf.inc.c",
        "    if(g_tx_active && !g_pa_tripped){ pin_pc4_rx_frontend(0);", "    if(g_tx_active){ pin_pc4_rx_frontend(0);")
    mut("a tripped key is re-keyed", "rf.inc.c", "    if(g_tx_active && g_pa_tripped){ rf_tx_off(); g_keydown_tripped = 1u; return 0; }", "")
    mut("the S4-4 refusal hides the trip from the loops", "rf.inc.c", "rf_tx_off(); g_keydown_tripped = 1u; return 0; }", "rf_tx_off(); return 0; }")
    mut("the interlock un-key hides the trip from the loops", "rf.inc.c",
        "        g_keydown_tripped = 1u;", "")
    mut("the landing releases the bus before rf_tx_off (the old order)", "main.c",
        "                   k_mutex_lock(&g_bus);       /* recursive: +1 on the faulting command's own leaked hold */\n", "")
    mut("the landing skips the raw PA-off", "main.c", "                   pa_fault_land();", "")
    mut("a refused re-key leaves the key up", "rf.inc.c",
        "          if(g_tx_active) rf_tx_off();", "          if(0) rf_tx_off();")
    mut("radio_over no longer refuses the press", "mode_fm.inc.c",
        "        uint16_t why = rf_tx_refusal(g_cur_khz, !g_tx_active);", "        uint16_t why = 0;")
    mut("hw_apply checks a refused key", "engine.inc.c", "if(keyed && g_hw_ack_check){", "if(g_hw_ack_check){")
    mut("tx_key arms after a refused key", "mode_dmr.inc.c",
        "      if(!g_tx_active){ g_txk_refused++; return; }\n", "\n")
    mut("an owed-drive key filed again as E-0305", "engine.inc.c",
        "else if(!g_hop_drive_owed) fault_note(E_TX_NOCARRIER", "else fault_note(E_TX_NOCARRIER")
    mut("fm_over sends WM2 after a refused key", "mode_fm.inc.c",
        "      if(!g_tx_active){ g_txk_refused++; audio_quiet_end(); return 0; }\n", "\n")
    mut("a new key during power-off is not refused", "rf.inc.c",
        "    if(new_key && g_pwr_off_ms >= PWR_OFF_DEBOUNCE_MS) return E_TX_PWROFF;\n", "\n")
    mut("dac0_apc trip test outside PRIMASK", "rf.inc.c",
        '    uint32_t pm; __asm__ volatile("mrs %0, primask\\n\\tcpsid i" : "=r"(pm) :: "memory");\n    if(g_pa_tripped) c = 0u;',
        '    uint32_t pm = 0;\n    if(g_pa_tripped) c = 0u;')
    mut("the landing releases g_bus only", "main.c", "{ &g_bus, &g_adc, &g_i2c, &g_call_mx, &g_nand, &g_nvs_lock }", "{ &g_bus }")
    mut("the landing does not release the NAND lock", "main.c", "{ &g_bus, &g_adc, &g_i2c, &g_call_mx, &g_nand, &g_nvs_lock }",
        "{ &g_bus, &g_adc, &g_i2c, &g_call_mx, &g_nvs_lock }")
    mut("the landing does not release the store lock", "main.c", "{ &g_bus, &g_adc, &g_i2c, &g_call_mx, &g_nand, &g_nvs_lock }",
        "{ &g_bus, &g_adc, &g_i2c, &g_call_mx, &g_nand }")
    mut("a new mutex not released", "adc.inc.c", "static k_mutex g_adc;", "static k_mutex g_adc;\nstatic k_mutex g_spi;")
    mut("DAC0 driven through its LEFT-aligned register", "rf.inc.c", "static void dac0_apc(",
        "static void dac0_pokel(void){ REG(0x4000740Cu) = 0x1000u; }\nstatic void dac0_apc(")
    mut("DAC0 driven through the concurrent DACC register", "rf.inc.c", "static void dac0_apc(",
        "static void dac0_pokec(void){ REG(0x40007420u) = 0x00FF00FFu; }\nstatic void dac0_apc(")
    mut("DAC0 raised with |= through its alias", "rf.inc.c", "static void dac0_apc(",
        "static void dac0_pokeo(void){ DAC0_DHR |= 0x80u; }\nstatic void dac0_apc(")
    mut("a raw write elsewhere whose TEXT also appears inside dac0_apc", "rf.inc.c", "static void dac0_apc(",
        "static void dac0_g4(uint16_t c){ DAC0_DHR = (uint32_t)((uint32_t)c << 4); }\nstatic void dac0_apc(")
    mut("DAC0 through a cast pointer, 0X / UL spelling", "rf.inc.c", "static void dac0_apc(",
        "static void dac0_g4p(void){ *(volatile uint32_t *)0X40007408UL = 0x100u; }\nstatic void dac0_apc(")
    mut("a raw nonzero DAC0 write elsewhere", "rf.inc.c", "static void dac0_apc(", "static void dac0_poke(void){ REG(0x40007408u) = 0x100u; }\nstatic void dac0_apc(")
    mut("release witness reset after the refusals", "mode_dmr.inc.c",
        "    g_dmr_tx_end_release = 0; g_dmr_keyed = 0;\n", "\n")
    mut("dmr2 ber arms after a refused key", "mode_dmr.inc.c",
        "        if(!g_tx_active){ g_txk_refused++; puts_(\"dmr2 ber: key REFUSED", "        if(0){ g_txk_refused++; puts_(\"dmr2 ber: key REFUSED")
    # rule 8 (#166): the console's readers
    mutc("the old rule: every loop reads the console a byte at a time (no outside-a-command branch)", "io.inc.c",
         r"if\(!io_cmd_context\(\)\)\{", "if(0){", scope="io_abort_requested")
    mutc("outside a command a non-stop byte is read and thrown away", "io.inc.c",
         r"(?P<x>if\(!g_io_holding\))", "(void)io_getc(); if(!g_io_holding)", scope="io_abort_requested")
    mutc("outside a command a stop key no longer ends the over", "io.inc.c",
         r"(?P<x>g_io_abort_latch = 1; return 1;) \}\s*if\(!g_io_holding\)", "", scope="io_abort_requested")
    mutc("the outside branch falls through to the read", "io.inc.c",
         r"(?P<x>return 0;)\s*\}\s*char c = io_getc\(\);", "", scope="io_abort_requested")
    mutc("the PA cap no longer first", "io.inc.c", r"(?P<x>keydown_check\(\);)\s*if\(g_ctlb_keying\)", "",
         scope="io_abort_requested")
    mutc("Ctrl-D dropped from the stop keys", "io.inc.c", r"(?P<x> \|\| c==4)", "", scope="io_is_stop")
    mutc("any thread counts as the command's", "main.c", r"(?P<x> && \(!k_started \|\| mon_fault_slot\(\) == 0\))", "",
         scope="io_cmd_context")
    mutc("repl stops marking the command", "main.c", r"(?P<x>g_io_in_cmd = 1; )dispatch\(argc,argv\);", "")
    mutc("the console landing keeps the command mark", "main.c", r"(?P<x>g_io_in_cmd = 0;)\s*k_mutex_lock\(&g_call_mx\);", "",
         scope="mon_fault_land_owners")
    mutc("the scan takes the bytes ahead even with no stop key", "usb_cdc.c",
         r"(?P<x>rx_clean = len;)\s*usb_unlock\(_p\); return -1;", "rx_t = rx_h; rx_clean = 0;")
    mutc("the scan forgets where it got to", "usb_cdc.c", r"for \(uint16_t i = (?P<x>rx_clean); i < len; i\+\+\)", "0")
    mutc("getc does not count the stop-free bytes down", "usb_cdc.c", r"(?P<x>if \(rx_clean\) rx_clean--;)", "")
    mutc("`usb` stops printing the held counter", "misc_cmds.inc.c", r"(?P<x>putdec\(g_io_held\);)", "", scope="cmd_usb")
    mutc("`usb` stops printing the stray counter", "misc_cmds.inc.c", r"(?P<x>putdec\(g_io_stray\);)", "", scope="cmd_usb")
    for name, mutated in cases:
        if check(mutated):
            print("  caught: %s" % name)
        else:
            print("  MISSED: %s" % name); rc = 1
    print("selftest: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check(sources())
    if bad:
        print("check_pa_interlock FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    src = sources()
    kd = _num(src.get("monparse.h", ""), r"#define\s+MP_PA_INTERLOCK_S\s+(\d+)")
    mm = re.search(r"#define\s+STALL_RESET_MS\s+\(\(MP_PA_INTERLOCK_S\s*\+\s*(\d+)u?\)", src.get("kernel.inc.c", ""))
    st = (kd + int(mm.group(1))) * 1000 if mm else -1
    print("PA interlock: wired into SysTick above the k_started split, raw BRR drop, ceiling "
          "%d ms (MP_PA_INTERLOCK_S=%d, the ONE limit) and proof escape both inside the %d ms stall reset"
          % (kd * 1000, kd, st))
    return 0


if __name__ == "__main__":
    sys.exit(main())

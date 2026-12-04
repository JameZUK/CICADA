"""check_call_actions — every action bit the call FSM can return must actually be performed.

call_fsm.inc.c is a PURE decision function: it returns a bitmask and touches no device. That is what
makes it host-testable (15/15 injected) — but it also means the FSM being right proves nothing about
the call working. Something has to PERFORM the mask, and that is call_do() in call_wire.inc.c.

THE FAILURE THIS CATCHES. Add a CALL_DO_* bit — say a distinct ringback, or a "send SESSION KEY" —
wire it into the FSM, cover it in callfsmhost, and forget call_do(). Every test passes. The FSM
returns the bit, nothing acts on it, and the call silently misbehaves in a way no host test can see
because no host test drives the glue. This is the same shape as check_menu_setters: a control with
no apply case.

Note: WHAT IT CANNOT CHECK: whether call_do performs the bit CORRECTLY, only that it mentions it. The
correctness of an emission is a bench question.

Order-only prerequisite of `make` (target: callactioncheck).
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
def strip_comments(src):
    out, i, n = [], 0, len(src)
    while i < n:
        if src.startswith("/*", i):
            j = src.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append("".join(c if c == "\n" else " " for c in src[i:j])); i = j
        elif src.startswith("//", i):
            j = src.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        else:
            out.append(src[i]); i += 1
    return "".join(out)


def body_of(src, sig):
    m = re.search(sig, src)
    if not m:
        return None
    i = src.index("{", m.end() - 1); d = 0
    for j in range(i, len(src)):
        if src[j] == "{": d += 1
        elif src[j] == "}":
            d -= 1
            if d == 0: return src[i:j + 1]
    return None


def main():
    errs = []
    fsm_p, wire_p = fwsrc.path("call_fsm.inc.c"), fwsrc.path("call_wire.inc.c")
    for p in (fsm_p, wire_p):
        if not os.path.exists(p):
            print("check_call_actions FAILED: %s is missing" % os.path.basename(p)); return 1
    fsm  = strip_comments(open(fsm_p, errors="ignore").read())
    wire = strip_comments(open(wire_p, errors="ignore").read())

    bits = re.findall(r'#define\s+(CALL_DO_[A-Z_]+)\s', fsm)
    if not bits:
        print("check_call_actions FAILED: parsed ZERO CALL_DO_* bits — the format changed, so this "
              "gate would pass anything. Fix the parser, do not ignore this.")
        return 1

    do = body_of(wire, r'static void call_do\s*\([^)]*\)\s*\{')
    if do is None:
        errs.append("call_wire.inc.c has no call_do() — nothing performs the FSM's decisions")
    else:
        for b in bits:
            if not re.search(r'\b' + b + r'\b', do):
                errs.append("%s is returned by the FSM but call_do() never acts on it — the "
                            "transition would silently do nothing on the radio" % b)

    # THE RX LC OFFSET. call_rx_lc gets the raw lc77 burst: b[0] 0x43, b[1] the DATA TYPE, b[2] the length, b[3..11] the
    # 9-byte LC. b[1] is the data type (lc_pi.h's "FLCO byte" is stock's name for it), not the FLCO: parsing from b + 1
    # reads every PI header as a group call to 0x10f500 and every voice header as a bad FLCO. The frame -> LC step is
    # ONE function, call_lc_from_burst (call_accept.inc.c), proven on captured bursts by callhost (+ a b+1 mutant); this
    # gate pins that call_rx_lc goes through it and that it reads the LC at b + 3 with the whole LC present (n >= 12).
    rx = body_of(wire, r'static void call_rx_lc\s*\([^)]*\)\s*\{')
    acc_p = fwsrc.path("call_accept.inc.c")
    acc = strip_comments(open(acc_p, errors="ignore").read()) if os.path.exists(acc_p) else ""
    fb = body_of(acc, r'static int call_lc_from_burst\s*\([^)]*\)\s*\{')
    if rx is None:
        errs.append("call_wire.inc.c has no call_rx_lc() — the accept decision never runs on real air")
    else:
        if not re.search(r'call_lc_from_burst\s*\(\s*b\s*,\s*n\s*,', rx):
            errs.append("call_rx_lc() must take its LC from call_lc_from_burst(b, n, ...) — the one frame -> LC step, "
                        "tested on captured bursts (callhost)")
        if re.search(r'call_lc_parse\s*\(', rx):
            errs.append("call_rx_lc() parses an LC itself (call_lc_parse) — a second frame -> LC step beside "
                        "call_lc_from_burst; a second copy once read it at b + 1 for months")
    if fb is None:
        errs.append("call_accept.inc.c has no call_lc_from_burst() — nothing turns an lc77 burst into its LC")
    else:
        fb_real = re.split(r'#else', fb)[0]          # the shipped branch, not the CALL_FAULT_LC_AT_B1 mutant
        if not re.search(r'call_lc_parse\s*\(\s*b\s*\+\s*3\s*,', fb_real):
            errs.append("call_lc_from_burst() must parse the LC at b + 3 (b[1] is the burst DATA TYPE, b[2] its "
                        "length; captured `43 01 09 | 00 10 40 | 00 00 09 | fc c1 9c`)")
        if not re.search(r'n\s*<\s*12\b', fb_real):
            errs.append("call_lc_from_burst() must refuse n < 12 (marker, type, length + the 9-byte LC) before "
                        "parsing — otherwise a short burst reads past its end")

    # a re-init of the FSM is the end of any call the old one held: call_wire_init releases the call's forced AES before
    # call_fsm_init, through the ONE release VOICE_STOP uses.
    ini = body_of(wire, r'static void call_wire_init\s*\(void\)\s*\{')
    if ini is None or not re.search(r'call_voice_release\s*\(\s*\)\s*;(?:(?!call_fsm_init).)*?\s*call_fsm_init\s*\(', ini, re.S):
        errs.append("call_wire_init() does not call call_voice_release() before call_fsm_init() — `call me` / a role change "
                    "re-inits the FSM to IDLE with AES still forced and the menu reading off")
    if do is not None and not re.search(r'CALL_DO_VOICE_STOP\)\s*\{\s*call_voice_release\s*\(\s*\)\s*;', do):
        errs.append("call_do()'s VOICE_STOP does not go through call_voice_release() — two releases of the call's AES")
    # this radio's own over is call activity: dmr_over feeds the FSM's silence timer at key AND at unkey
    md_p = fwsrc.path("mode_dmr.inc.c")
    md = strip_comments(open(md_p, errors="ignore").read()) if os.path.exists(md_p) else ""
    ov = body_of(md, r'static void dmr_over\s*\(engine_ctx \*c, const over_policy \*p\)\s*\{') or ""
    if not re.search(r'if\(keyed_ok\) call_own_over\(\);\s*if\(keyed_ok\) DMR_DRIVER\.tx_sustain\(c\);\s*'
                     r'DMR_DRIVER\.tx_unkey\(c\);\s*if\(keyed_ok\)\s*tone_roger\(\);\s*if\(keyed_ok\) call_own_over\(\);', ov):
        errs.append("dmr_over() does not call call_own_over() at key and at unkey — a talker hangs up its own private call "
                    "after CALL_IDLE_MS and the next over keys plain")
    own = body_of(wire, r'static void call_own_over\s*\(void\)\s*\{') or ""
    if not re.search(r'g_call\.phase == CALL_ST_ACTIVE\)\s*CALL_TOUCH\(call_voice_seen\(&g_call,', own):
        errs.append("call_own_over() does not feed call_voice_seen() while ACTIVE")
    # ONE CALL CLOCK that never stops: g_menu_ms is frozen during a console over/listen (panel idle tick), so on it the
    #   FSM's timers would jump by the whole over at once and the silence timeout would hang up the call the over just
    #   fed.
    cn = body_of(wire, r'static uint32_t call_now\s*\(void\)\s*\{') or ""
    if not re.fullmatch(r'\{\s*return g_boot_ms;\s*\}', cn):
        errs.append("call_wire.inc.c: call_now() is not `return g_boot_ms;` — the call FSM needs a clock that runs through "
                    "an over")
    for m in re.finditer(r'\b(g_menu_ms|k_ticks|xch_now\s*\(|DWT_CYCCNT)', wire):
        errs.append("call_wire.inc.c:%d reads %s — the call FSM has ONE clock, call_now()"
                    % (wire.count("\n", 0, m.start()) + 1, m.group(1)))

    # one thread at a time in the FSM (preemptive kernel): every step of g_call runs inside the PRIMASK section
    # (CALL_STEP / CALL_TOUCH), and its action mask is performed after it
    for m in re.finditer(r'\b(call_(?:tick|place|answer_local|hangup|rx_call|rx_ack|rx_end|voice_seen|fsm_init))\s*\(\s*&g_call\b', wire):
        pre = wire[max(0, m.start() - 12):m.start()]
        if not re.search(r'CALL_(?:STEP|TOUCH)\($', pre):
            errs.append("call_wire.inc.c:%d steps the call FSM (%s) outside CALL_STEP/CALL_TOUCH — two threads can interleave "
                        "inside one transition" % (wire.count("\n", 0, m.start()) + 1, m.group(1)))
    # ... and step + action run under g_call_mx, so a second thread's step cannot land between them
    raw_cw = open(fwsrc.path("call_wire.inc.c"), errors="ignore").read()
    if not re.search(r'#define CALL_STEP\(expr\) do \{ k_mutex_lock\(&g_call_mx\); \{ uint32_t cs_pm_ = xch_crit_enter\(\); '
                     r'uint16_t cs_act_ = \(uint16_t\)\(expr\); \\\s*'
                     r'xch_crit_exit\(cs_pm_\); call_do\(cs_act_\); \} k_mutex_unlock\(&g_call_mx\); \} while \(0\)', raw_cw):
        errs.append("call_wire.inc.c: CALL_STEP no longer steps inside xch_crit and acts after it, both under g_call_mx "
                    "")
    rx = re.search(r'k_mutex_lock\(&g_call_mx\);[^\n]*\n\s*g_call_from_rx = 1;(.*?)g_call_from_rx = 0;\s*k_mutex_unlock\(&g_call_mx\);',
                   wire, re.S)
    if not rx or "CALL_STEP(call_rx_call" not in rx.group(1):
        errs.append("call_wire.inc.c: call_rx_ctl sets g_call_from_rx outside g_call_mx — another thread's step reads it")
    # a received CALL_ACK steps the FSM with its STATUS (aesfh_call_t.status), never .flags (0 = ACCEPT)
    if not re.search(r"case AESFH_CT_CALL_ACK:\s*CALL_STEP\(call_rx_ack \(&g_call, call_now\(\), c\.call_nonce, c\.status, from_idx\)\);", wire):
        errs.append("call_wire.inc.c: a received CALL_ACK is not stepped with c.status — a REJECT/BUSY reads as ACCEPT")
    # a re-init mid-call hangs up FIRST (CALL_END + VOICE_STOP), before the FSM goes back to IDLE
    wi = re.search(r"static void call_wire_init\(void\)\s*\{(.*?)CALL_TOUCH\(call_fsm_init\(&g_call", wire, re.S)
    if not wi or not re.search(r"if \(g_call\.phase != CALL_ST_IDLE\) \{\s*(?:#ifndef CALL_FAULT_REINIT_SILENT[^\n]*\n\s*)?ui_notify\([^;]*;\s*"
                               r"CALL_STEP\(call_hangup\(&g_call, call_now\(\)\)\);", wi.group(1)):
        errs.append("call_wire.inc.c: call_wire_init re-inits a LIVE call to IDLE without hanging it up — no CALL_END to the "
                    "peer, AES dropped with no notice")
    # ONE thread re-inits: the body runs under g_call_mx with g_call_ready re-tested inside, and the lock is released on
    # the way out
    wb = re.search(r"static void call_wire_init\(void\)\s*\{(.*?)\n\}", wire, re.S)
    if not wb or not re.search(r"if \(g_call_ready\) return;\s*(?:#ifndef CALL_FAULT_REINIT_UNLOCKED[^\n]*\n\s*)?"
                               r"k_mutex_lock\(&g_call_mx\);\s*if \(g_call_ready\) \{ k_mutex_unlock\(&g_call_mx\); return; \}", wb.group(1)) \
            or not re.search(r"call_tg_follow\(g_dmr_tg\);\s*(?:#ifndef CALL_FAULT_REINIT_UNLOCKED\s*)?k_mutex_unlock\(&g_call_mx\);\s*(?:#endif\s*)?$", wb.group(1)):
        errs.append("call_wire.inc.c: call_wire_init runs unlocked (or does not re-test g_call_ready under g_call_mx) — two threads "
                    "re-init at once and the late call_fsm_init wipes the other's ring / ACTIVE call")
    # a call message is built under the index its FSM was opened under (carried in the queue), never the live g_my_idx
    # read at send time — the re-init's hang-up is queued after the caller changed it
    cb = re.search(r"static unsigned call_build\(.*?\n\}", wire, re.S)
    if not cb or re.search(r"aesfh_call_\w+\(msg, (?:g_hseed|ckey\(\)), g_my_idx", cb.group(0)) or "from = g_call_txq.from_idx;" not in cb.group(0) \
            or not re.search(r"#ifndef CALL_FAULT_FROM_LIVE_IDX[^\n]*\n\s*g_call_txq\.from_idx = g_call\.my_idx;", wire):
        errs.append("call_wire.inc.c: a call message is sealed with the live g_my_idx at send time — the D8-1 hang-up's CALL_END "
                    "leaves under the NEW index and the peer drops it")
    v3 = strip_comments(open(fwsrc.path("v3lease_store.inc.c"), errors="ignore").read())
    if not re.search(r"static void v3lease_idx_sync\(void\)\{ k_mutex_lock\(&g_call_mx\); uint16_t n = nid_my_idx\(\(uint16_t\)\(g_v3ctr\.role & 1u\)\); if\(n != g_my_idx\)\{ g_my_idx = n; g_call_ready = 0; \} k_mutex_unlock\(&g_call_mx\); \}", v3):
        errs.append("v3lease_store.inc.c: a role write that leaves the index unchanged re-inits the call FSM — a live call is "
                    "hung up with a false 'identity changed', or it writes the index outside g_call_mx")
    # `call me <the same idx>` is not an identity change either
    if not re.search(r"if \(\(uint16_t\)v != g_my_idx\) \{ g_my_idx = \(uint16_t\)v; g_call_ready = 0; \}", wire):
        errs.append("call_wire.inc.c: `call me <idx>` with the current index re-inits the call FSM — a live call is hung up with a "
                    "false 'identity changed'")
    # the FSM must stay pure: it decides, it does not emit
    for bad in ("ctlb_tx_message", "lcd_", "ui_notify", "hw_", "aesfh_call_request"):
        if re.search(r'\b' + bad, fsm):
            errs.append("call_fsm.inc.c references `%s` — the FSM must stay a PURE decision "
                        "function, or it stops being host-testable and the GUI/Radio boundary goes "
                        "with it" % bad)

    if errs:
        print("check_call_actions FAILED:")
        for e in errs: print("   " + e)
        return 1
    print("check_call_actions: PASS — all %d CALL_DO_* bit(s) performed by call_do(); the FSM stays "
          "pure" % len(bits))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — an FSM bit nothing performs."""
    import gateproof
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    cw, md = fw("call_wire.inc.c"), fw("mode_dmr.inc.c")
    return gateproof.prove(__file__, [
        ("a new CALL_DO_* bit that call_do() never acts on", "call_fsm.inc.c", None,
         "\n#define CALL_DO_ZZ_SELFTEST  0x8000u\n"),
        ("a re-init keeps the call's forced AES", "call_wire.inc.c",
         cw, code_mutant(cw, r"call_voice_release\(\);", "", scope=r"static void call_wire_init\s*\(")),
        ("the key does not count as call activity", "mode_dmr.inc.c",
         md, code_mutant(md, r"if\(keyed_ok\) call_own_over\(\);", "", nth=0, scope=r"static void dmr_over\s*\(")),
        ("the unkey does not count as call activity", "mode_dmr.inc.c",
         md, code_mutant(md, r"if\(keyed_ok\) call_own_over\(\);", "", nth=1, scope=r"static void dmr_over\s*\(")),
        ("call_own_over feeds nothing", "call_wire.inc.c",
         "    if (g_call_ready && g_call.phase == CALL_ST_ACTIVE) CALL_TOUCH(call_voice_seen(&g_call, call_now()));", ""),
        ("the call FSM back on the frozen menu clock", "call_wire.inc.c",
         "static uint32_t call_now(void) { return g_boot_ms; }", "static uint32_t call_now(void) { return g_menu_ms; }"),
        ("one FSM input on another clock", "call_wire.inc.c",
         "CALL_STEP(call_tick(&g_call, call_now()));", "CALL_STEP(call_tick(&g_call, g_menu_ms));"),
        ("a timeout step outside the critical section", "call_wire.inc.c",
         "CALL_STEP(call_tick(&g_call, call_now()));", "call_do(call_tick(&g_call, call_now()));"),
        ("the RX LC hook touches the FSM bare", "call_wire.inc.c",
         "        CALL_TOUCH(call_voice_seen(&g_call, call_now()));", "        call_voice_seen(&g_call, call_now());"),
        ("CALL_STEP acts inside the section", "call_wire.inc.c",
         "xch_crit_exit(cs_pm_); call_do(cs_act_); } k_mutex_unlock", "call_do(cs_act_); xch_crit_exit(cs_pm_); } k_mutex_unlock"),
        ("the ACK's flags read as its status", "call_wire.inc.c",
         "c.call_nonce, c.status, from_idx)); break;", "c.call_nonce, c.flags, from_idx)); break;"),
        ("CALL_STEP acts outside the call lock", "call_wire.inc.c",
         "call_do(cs_act_); } k_mutex_unlock(&g_call_mx); } while (0)", "} k_mutex_unlock(&g_call_mx); call_do(cs_act_); } while (0)"),
        ("g_call_from_rx set outside the lock", "call_wire.inc.c",
         cw, code_mutant(cw, r"k_mutex_lock\(&g_call_mx\);", "", scope=r"static int call_rx_ctl\s*\(")),
        ("the re-init drops a live call silently", "call_wire.inc.c",
         "        CALL_STEP(call_hangup(&g_call, call_now()));\n#endif", "#endif"),
        ("the END sealed with the live index", "call_wire.inc.c",
         "mlen = aesfh_call_end(msg, ckey(), from,", "mlen = aesfh_call_end(msg, ckey(), g_my_idx,"),
        ("the queue takes the live index", "call_wire.inc.c",
         "    g_call_txq.from_idx = g_call.my_idx;   /* the index", "    g_call_txq.from_idx = g_my_idx;   /* the index"),
        ("the re-init runs unlocked", "call_wire.inc.c",
         "    k_mutex_lock(&g_call_mx);\n    if (g_call_ready) { k_mutex_unlock(&g_call_mx); return; }\n", ""),
        ("the re-init does not re-test under the lock", "call_wire.inc.c",
         "    if (g_call_ready) { k_mutex_unlock(&g_call_mx); return; }\n", ""),
        ("call me with the same index re-inits", "call_wire.inc.c",
         "if ((uint16_t)v != g_my_idx) { g_my_idx = (uint16_t)v; g_call_ready = 0; }", "{ g_my_idx = (uint16_t)v; g_call_ready = 0; }"),
        ("the index sync writes outside g_call_mx", "v3lease_store.inc.c",
         "{ k_mutex_lock(&g_call_mx); uint16_t n", "{ uint16_t n"),
        ("every role write re-inits the call FSM", "v3lease_store.inc.c",
         "if(n != g_my_idx){ g_my_idx = n; g_call_ready = 0; }", "{ g_my_idx = n; g_call_ready = 0; }"),
        ("call_rx_lc parses the LC itself again, at b + 1", "call_wire.inc.c",
         "    r = call_lc_from_burst(b, n, &l);", "    r = call_lc_parse(b + 1, &l) ? 1 : -1;"),
        ("the frame -> LC step reads at b + 1", "call_accept.inc.c",
         "    return call_lc_parse(b + 3, out) ? 1 : -1;\n#else", "    return call_lc_parse(b + 1, out) ? 1 : -1;\n#else"),
        ("the frame -> LC step skips its length check", "call_accept.inc.c",
         "    if (n < 12) return 0;\n    t =", "    t ="),
        # POSITIVE CONTROL for the comment stripper. If /* */ were not removed, a bit that exists
        #   only in prose would be demanded of call_do() and the gate would block correct code.
        ("...the same bit, but only inside a comment", "call_fsm.inc.c", None,
         "\n/* #define CALL_DO_ZZ_SELFTEST  0x8000u  (prose, not a bit) */\n", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

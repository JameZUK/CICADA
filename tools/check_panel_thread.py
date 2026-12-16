#!/usr/bin/env python3
"""check_panel_thread — the panel never does radio work, and the radio loops never do panel work (R-U2, R-U3).

RULES — each one a defect class:
  1. km_dispatch() (the keypad, run by the console idle tick with NO g_bus) must not reach rf_tune: chan_step ->
     chan_load -> rf_tune for UP/DOWN is an AT1846S write racing the RX service's transactions. The channel knob has the
     right shape — the 1 ms poll accumulates g_chan_pending, chan_service applies it on t_service with the bus held —
     and R-U2 says the GUI requests and never locks. RULE: km_dispatch() names neither chan_step( nor rf_tune( (it calls
     chan_request_step).
  2. The backlight idle clock must not subtract DWT_CYCCNT stamps: at 120 MHz DWT wraps every 35.79 s, so the elapsed
     time is taken modulo 35.79 s and the menu's 60 s option never blanks. RULE: bl_activity() and bl_service() do not
     read DWT_CYCCNT (they use g_boot_ms, the 1 ms SysTick count).
  3. chan_service() — the CONSUMER of g_chan_pending — must not decrement it with a plain read-modify-write the EXTI
     encoder ISR can land inside (a lost or re-applied detent). RULE: chan_service() takes the count under
     mon_irq_save() and never ++/-- g_chan_pending itself.
  4. a `ptt sim` deadline on k_ticks never releases in the no-RTOS recovery mode (k_ticks does not advance there).
     RULE: ptt_pressed() does not read k_ticks.
 10. `ptt sim <ms> [<gap> <ms>]...` is a SCHEDULE of up to PTT_SIM_N presses (human-style PTT taps) read inside the ONE
     PTT reader. RULE: main.c's parser clears the old schedule first, bounds EVERY press to MP_PA_INTERLOCK_S and every
     gap to 60 s, loops at most PTT_SIM_N, and publishes the count LAST; ptt_pressed() walks at most PTT_SIM_N slots and
     ends the schedule when every press is over (else a simulated press outlives its window).
  NO NON-RADIO WORK INSIDE A RADIO LOOP (R-U3: timing is critical). A main-screen frame (43-104 ms) painted INSIDE the
  TX frame-relay loop every 250 ms makes ~100 relay gaps > 90 ms per over, and burst FH loses the call in about half the
  legs. The panel runs on its own thread, t_ui (rtos.inc.c). RULES:
  5. every RADIO-LOOP <name> ... RADIO-LOOP-END <name> bracket (tx_relay in mode_dmr.inc.c, fm_tx in mode_fm.inc.c)
     exists once, and calls nothing that paints, prints or saves: ui_* lcd_* menu_* km_* putc_ puts_ putdec puthex nv_*
     nvs_*.
  6. the radio drivers (mode_dmr.inc.c, mode_fm.inc.c) never call ui_tick( or menu_paint_now( anywhere (a console listen
     loop that paints holds g_bus once a second).
  7. ui_tick() and menu_paint_now() open with the ownership guard (ui_panel_mine, else count g_ui_offthread and return) —
     the runtime twin of this gate, for the transitive call a text check cannot see.
  8. the console idle loop (wait_key) and heartbeat_tick() paint or scan the keypad only single-threaded (!k_started).
  9. the panel reads the pairing park READ-ONLY: ui_gather() calls neither bfh_enabled( nor pair_hop_parked( (those run
     an expired park's restore — rf_tune under g_bus — found by call-graph reachability), and ping_wire.inc.c (console
     thread) requests a repaint (menu_view_repaint) instead of calling menu_paint_now(.
 12. THE PANEL COMPUTES NO CRYPTO. A Plan ID row that runs aesfh_cfg_digest (HKDF + AES + CMAC, ~1.8 KB of stack by
     -fstack-usage) inside t_ui's paint — t_ui is 2560 B with 460 B free — soft-resets the radio when the Hop Plan page
     scrolls to it. RULE: bp_menu_digest() (bandplan_store.inc.c, the row's formatter) and menu_render.inc.c name no
     crypto call (aesfh_cfg_digest hkdf_sha256 aes256_init aes256_cmac sha256 bp_blob); the console idle loop (main.c
     wait_key) runs bp_menu_digest_service(, which publishes the value the row reads.
Code only (comments stripped), tokens not substrings (R-C5).

  check_panel_thread.py             gate the tree
  check_panel_thread.py --selftest  each rule broken in turn must FAIL
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
def strip(c):
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", c, flags=re.S))


def body(src, sig):
    m = re.search(sig, src)
    if not m:
        return None
    i = src.index("{", m.end() - 1); d = 0
    for j in range(i, len(src)):
        d += src[j] == "{"; d -= src[j] == "}"
        if d == 0:
            return src[i:j + 1]
    return None


def check(panel, chan=None):
    bad = []
    if chan is not None:
        cs = body(strip(chan), r"static void chan_service\(void\)\{")
        if cs is None:
            bad.append("chan_service() not found in channels.inc.c")
        elif "mon_irq_save()" not in cs or re.search(r"g_chan_pending\s*(\+\+|--)", cs):
            bad.append("chan_service() modifies g_chan_pending outside an IRQ-masked take — the encoder ISR can land "
                       "inside the read-modify-write and a detent is lost")
    s = strip(panel)
    kd = body(s, r"static void km_dispatch\(const char \*name\)\{")
    if kd is None:
        bad.append("km_dispatch() not found in panel.inc.c")
    else:
        for tok in ("chan_step", "rf_tune", "chan_load"):
            if re.search(r"\b%s\s*\(" % tok, kd):
                bad.append("km_dispatch() calls %s() — the keypad runs without g_bus; queue the step "
                           "(chan_request_step) and let chan_service apply it (R-U2)" % tok)
        if not re.search(r"\bchan_request_step\s*\(", kd):
            bad.append("km_dispatch() no longer requests a channel step for UP/DOWN")
    pp = body(s, r"static int ptt_pressed\(void\)\{")
    if pp is None:
        bad.append("ptt_pressed() not found in panel.inc.c")
    elif re.search(r"\bk_ticks\b", pp):
        bad.append("ptt_pressed() times `ptt sim` on k_ticks — frozen in recovery mode, so the press never releases")
    for fn in ("bl_activity", "bl_service"):
        b = body(s, r"static void %s\(void\)\{" % fn)
        if b is None:
            bad.append("%s() not found in panel.inc.c" % fn); continue
        if re.search(r"\bDWT_CYCCNT\b", b):
            bad.append("%s() times the backlight on DWT_CYCCNT — it wraps every 35.79 s at 120 MHz" % fn)
    return bad


FORBID_465 = re.compile(r"\b(ui_\w+|lcd_\w+|menu_\w+|km_\w+|putc_|puts_|putdec|puthex|nv_\w+|nvs_\w+)\s*\(")
LOOPS_465 = (("mode_dmr.inc.c", "tx_relay"), ("mode_fm.inc.c", "fm_tx"))
GUARD_465 = re.compile(r"if\s*\(\s*!\s*ui_panel_mine\s*\(\s*\)\s*\)\s*\{\s*g_ui_offthread\s*\+\+\s*;\s*return\s*;\s*\}")


def cond_of(code, at):
    """the condition of the nearest `if(` before position `at` (paren-matched), or ''"""
    i = code.rfind("if(", 0, at)
    if i < 0:
        return ""
    d = 0
    for j in range(i + 2, len(code)):
        d += code[j] == "("; d -= code[j] == ")"
        if d == 0:
            return code[i + 3:j] if j < at else ""
    return ""


def check_465(f):
    """f: {filename: source}. Rules 5-9 of the docstring."""
    bad = []
    for fn, name in LOOPS_465:
        src = f[fn]
        a, b = "RADIO-LOOP %s " % name, "RADIO-LOOP-END %s " % name
        if src.count(a) != 1 or src.count(b) != 1 or src.index(a) > src.index(b):
            bad.append("%s: the RADIO-LOOP %s bracket is missing or broken (rule 5)" % (fn, name)); continue
        seg = strip(src[src.index(a):src.index(b)].split("*/", 1)[-1])
        for m in FORBID_465.finditer(seg):
            bad.append("%s: %s() inside the %s radio loop — non-radio work in a radio loop (R-U3, rule 5)" % (fn, m.group(1), name))
    for fn in ("mode_dmr.inc.c", "mode_fm.inc.c"):
        for tok in ("ui_tick", "menu_paint_now"):
            if re.search(r"\b%s\s*\(\s*\)\s*;" % tok, strip(f[fn])):
                bad.append("%s calls %s() — a radio driver paints the panel (rule 6; t_ui paints)" % (fn, tok))
    for fn, sig in (("ui_tick.inc.c", r"static void ui_tick\(void\)\{"), ("menu_render.inc.c", r"static void menu_paint_now\(void\)\s*\{")):
        bd = body(strip(f[fn]), sig)
        if bd is None or not GUARD_465.search(bd[:200]):
            bad.append("%s: the painter does not open with the ui_panel_mine() guard (rule 7)" % fn)
    for fn, sig, toks in (("main.c", r"static char wait_key\(void\)\{", ("km_tick_1ms", "ui_tick")),
                          ("audio.inc.c", r"static void heartbeat_tick\(void\)\{", ("ui_tick",))):
        bd = body(strip(f[fn]), sig)
        if bd is None:
            bad.append("%s: %s not found (rule 8)" % (fn, sig)); continue
        for tok in toks:
            for m in re.finditer(r"\b%s\s*\(\s*\)\s*;" % tok, bd):
                if "!k_started" not in cond_of(bd, m.start()):
                    bad.append("%s: %s() runs with the kernel up — the panel is t_ui's (rule 8)" % (fn, tok))
    g = body(strip(f["ui_tick.inc.c"]), r"static void ui_gather\(ui_state \*sp\)\{")
    if g is None:
        bad.append("ui_gather() not found (rule 9)")
    else:
        for tok in ("bfh_enabled", "pair_hop_parked"):
            if re.search(r"\b%s\s*\(" % tok, g):
                bad.append("ui_gather() calls %s() — it can run an expired park's restore (rf_tune, g_bus) from the panel (rule 9)" % tok)
    if re.search(r"\bmenu_paint_now\s*\(", strip(f["ping_wire.inc.c"])):
        bad.append("ping_wire.inc.c paints from the console thread — request a repaint (g_mr_view_drawn) instead (rule 9)")
    return bad


FILES_465 = ("mode_dmr.inc.c", "mode_fm.inc.c", "ui_tick.inc.c", "menu_render.inc.c", "main.c", "audio.inc.c", "ping_wire.inc.c")


def load_465():
    return {fn: open(fwsrc.path(fn)).read() for fn in FILES_465}


def load():
    return open(fwsrc.path("panel.inc.c")).read()


def check_sim(m, p):
    """Rule 10 — the simulated-press schedule: bounded, cleared first, published last, and ended by the reader."""
    m, p = _code(m), _code(p)   # the SHIPPED code: a `//`-commented line must not satisfy the raw-text needles
    bad = []
    pb = re.search(r'else if\(argc>2 && streq\(argv\[1\],"sim"\)\)\{(.*?)\n\s*putc_\(\'\\n\'\); return; \}', m, re.S)
    if not pb:
        return ["main.c: the `ptt sim` branch not found (rule 10)"]
    b = pb.group(1)
    i_clr, i_loop, i_pub = b.find("g_ptt_sim_n = 0u;"), b.find("for(int a = 2; a < argc && n < PTT_SIM_N; )"), b.find("g_ptt_sim_n = (uint8_t)n;")
    if i_clr < 0 or i_loop < 0 or i_pub < 0 or not (i_clr < i_loop < i_pub):
        bad.append("main.c `ptt sim`: the old schedule is not cleared FIRST, the loop is not bounded by PTT_SIM_N, or the count is "
                   "not published LAST (a reader could see presses that are not written yet) (rule 10)")
    if "if(ms > (uint32_t)MP_PA_INTERLOCK_S * 1000u) ms = (uint32_t)MP_PA_INTERLOCK_S * 1000u;" not in b:
        bad.append("main.c `ptt sim`: a press is no longer bounded to the PA interlock (rule 10)")
    if "if(g > 60000u) g = 60000u;" not in b:
        bad.append("main.c `ptt sim`: a gap is no longer bounded to 60 s (rule 10)")
    pp = body(p, r"static int ptt_pressed\(void\)\{") or ""
    if "i < n && i < PTT_SIM_N" not in pp or "if(!live) g_ptt_sim_n = 0;" not in pp:
        bad.append("panel.inc.c ptt_pressed(): the schedule walk is not bounded by PTT_SIM_N, or the reader never ends the schedule "
                   "when every press is over (rule 10)")
    return bad


def check_busy(m):
    """Rule 11 — the front-panel BUSY HOLD: it defers on the call's ONSET (radio_rx_busy, the predicate the background
    control key bracket uses — a delivery-only test leaves a ~400-500 ms blind onset, hit in 25 of 28 directions of a
    two-sided test), the button's key condition goes through ptt_busy_gate(), and a physical release ends a held
    press."""
    m = _code(m)   # the SHIPPED code: comment text must not disambiguate (a `//`-commented reset would pass)
    bad = []
    # the EVIDENCE is in ptt_chan_busy() (the range test asks it before it schedules an echo's press); ptt_busy_now() is
    # the setting on top of it — and FORCED for an echo's press (g_echo_tx), whatever the setting says
    nb = body(m, r"static int ptt_chan_busy\(void\)\{") or ""
    if not nb:
        return ["main.c: ptt_chan_busy() not found (rule 11)"]
    live = re.sub(r"#else.*?#endif", "", nb, flags=re.S)      # the shipped branch only (the #else is the R-C3 fault)
    if "if(radio_rx_busy_press()) return 1;" not in live:
        bad.append("main.c ptt_chan_busy(): the busy hold no longer defers on radio_rx_busy() — a press in the other radio's call "
                   "onset keys into it (rule 11)")
    bn = body(m, r"static int ptt_busy_now\(void\)\{") or ""
    if "return ptt_chan_busy();" not in bn:
        bad.append("main.c ptt_busy_now(): it no longer answers from ptt_chan_busy() — the operator's press and an echo's would be "
                   "held on different evidence (rule 11)")
    if "if(!(bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr) || g_echo_tx)) return 0;" not in bn:
        bad.append("main.c ptt_busy_now(): the busy hold is no longer FORCED for an echo's press — with Busy Hold off a radio "
                   "would key itself over traffic (rule 11)")
    bg = body(m, r"static int ptt_busy_gate\(void\)\{") or ""
    if "if(g_echo_tx){ echo_press_back(); return 0; }" not in bg:
        bad.append("main.c ptt_busy_gate(): an echo's press that meets a busy channel is no longer taken back — it would sound the "
                   "busy tone and notice on a radio nobody touched (rule 11)")
    if "&& !g_ptt_lockout && ptt_busy_gate() && ptt_permit_gate()){" not in m:
        bad.append("main.c wait_key(): the front-panel key condition no longer goes through ptt_busy_gate() then ptt_permit_gate() (rule 11)")
    # THE RELEASE BLOCK, BRACE-MATCHED: the key branch carries the same resets (rule 14), so with comments stripped a
    # fixed-size window could reach the key-branch copy and pass a deleted release reset
    rel = _block(m, "if(!ptt){")
    if not re.search(r"\bg_ptt_busy_held = 0u;", rel):
        bad.append("main.c wait_key(): a physical release no longer ends a held press (rule 11)")
    # IN THE RELEASE BRANCH: the key branch carries the same reset (rule 14), so a whole-file substring would be
    # satisfied by that copy (R-C5)
    if "g_ptt_was_held = 0u; g_ptt_permit = 0u;" not in rel:
        bad.append("main.c wait_key(): a release no longer resets the press's talk permit (rule 11, B3)")
    pg = body(m, r"static int ptt_permit_gate\(void\)\{") or ""
    if "if((uint32_t)(k_ticks - g_ptt_permit_t0) < PTT_PERMIT_MAX_MS) return 0;" not in pg or "g_ptt_permit = 2u;\n    return 1;" not in pg:
        bad.append("main.c ptt_permit_gate(): the wait is no longer BOUNDED by PTT_PERMIT_MAX_MS — a lost tone would block the key (rule 11, B3)")
    return bad


def _block(txt, opener):
    """the brace-matched body of the first `opener` (which ends in `{`); "" when absent — fails closed"""
    i = txt.find(opener)
    if i < 0:
        return ""
    d, j = 0, i + len(opener) - 1
    while j < len(txt):
        d += {"{": 1, "}": -1}.get(txt[j], 0)
        if d == 0:
            return txt[i:j + 1]
        j += 1
    return ""


def _code(txt):
    """comments stripped and the R-C3 `#else` fault branches removed: the shipped code only (G4, R-C5)"""
    t = re.sub(r"/\*.*?\*/", "", txt, flags=re.S)
    t = re.sub(r"//[^\n]*", "", t)
    return re.sub(r"#else.*?#endif", "", t, flags=re.S)


def check_b38(mdmr, misc, panel, main):
    """the batch-2 rules, on the SHIPPED code (comments and #else fault branches stripped):
    11b the busy predicate's open-transaction term counts only in DMR and for at most RX_TRANS_BUSY_MAX_MS since it
        opened, and the DMR leave closes it — otherwise a switch to FM during a DMR data over leaves every FM press
        "Channel busy" for good;
    12  `pa safe` and `dmr2 stop` cancel a pending `ptt sim` schedule and latch the PTT lockout — otherwise the
        schedule's next press keys the front-panel over again after the teardown, unsupervised;
    13  the background hold holds only while a press is PENDING a key (busy hold / talk permit), never while locked out,
        and the poll publishes no press while it is off — otherwise a stuck PA10 refuses every control over for good;
    11c the press counts only CONFIRMED evidence: carrier evidence whose latest source is a bare NEW_EVENT 0x0c does not
        hold it, nor the transaction's onset state (1) — the baseband reports a 0x0c after every retune of the radio's own
        (an idle dwell hop), and counted it held a press made just after that hop ~1 s ("Channel busy", the tone, a
        backoff; #202). The NEW_EVENT stamp keeps its code (the test reads it), and radio_rx_busy() — the re-arm guards,
        the dwell-edge wait, the burst-FH home, pairing — keeps the lone 0x0c: a re-arm must never restart the baseband
        under an onset."""
    bad = []
    md, mc, pn, mn = _code(mdmr), _code(misc), _code(panel), _code(main)
    tb = body(md, r"static int radio_rx_trans_busy\(void\)\{") or ""
    if "if(g_mode != MODE_DMR || (uint32_t)(k_ticks - g_dmr_rxtrans_ms) >= RX_TRANS_BUSY_MAX_MS) return 0;" not in tb \
            or "static int radio_rx_busy_press(void){ return radio_rx_call_active() || radio_carrier_confirmed() || radio_rx_trans_busy(); }" not in md:
        bad.append("mode_dmr.inc.c: the busy predicate's open transaction is not bounded (DMR only, RX_TRANS_BUSY_MAX_MS) — a stale "
                   "g_dmr_rxtrans holds every FM press 'Channel busy' (rule 11b)")
    if "static int radio_carrier_confirmed(void){ return radio_carrier_recent() && !(g_svc_csrc == 1u && g_svc_ccode == 0x0Cu); }" not in md:
        bad.append("mode_dmr.inc.c radio_carrier_confirmed(): a bare 0x0c counts as the press's carrier — the false carrier "
                   "after the radio's own dwell hop holds the press 'Channel busy' (rule 11c, #202)")
    if "return g_dmr_rxtrans == 2u;" not in tb:
        bad.append("mode_dmr.inc.c radio_rx_trans_busy(): the transaction's onset state holds the press — the 0x0c of the "
                   "radio's own dwell hop opens it (rule 11c, #202)")
    if "g_svc_carrier_arm++; g_svc_csrc = 1; g_svc_ccode = ev; }" not in md:
        bad.append("mode_dmr.inc.c: the NEW_EVENT carrier stamp no longer records its code — radio_carrier_confirmed() "
                   "reads it (rule 11c)")
    if "static int radio_rx_busy(void){ return radio_rx_call_active() || radio_carrier_recent() || g_dmr_rxtrans != 0u; }" not in md:
        bad.append("mode_dmr.inc.c radio_rx_busy(): the re-arm guards no longer count the lone 0x0c / the open "
                   "transaction — a re-arm could restart the baseband under an onset (rule 11c)")
    lv = body(md, r"static void dmr_drv_rx_leave\(void\)\{") or ""
    if "g_dmr_rxtrans = 0;" not in lv:
        bad.append("mode_dmr.inc.c dmr_drv_rx_leave(): the leave no longer closes the received transaction (rule 11b)")
    if "g_dmr_rxtrans_ms = k_ticks;" not in md:
        bad.append("mode_dmr.inc.c: the transaction's open time is never stamped (rule 11b)")
    pa = body(mc, r"static void cmd_pa\(int argc, char \*argv\[\]\)") or ""
    ds = md[md.find('streq(argv[1], "stop")'):][:3000] if 'streq(argv[1], "stop")' in md else ""
    for nm, b_ in (("`pa safe` (misc_cmds.inc.c)", pa), ("`dmr2 stop` (mode_dmr.inc.c)", ds)):
        if "g_ptt_sim_n = 0u; g_ptt_lockout = 1u; g_ptt_rel = 0u;" not in b_:
            bad.append("%s no longer cancels a pending `ptt sim` schedule and latches the PTT lockout (rule 12)" % nm)
    if ds and "if(g_mode != MODE_DMR)" in ds and ds.find("g_ptt_sim_n = 0u;") > ds.find("if(g_mode != MODE_DMR)"):
        bad.append("`dmr2 stop` cancels the schedule only in DMR (after its FM early return) (rule 12)")
    hb = body(pn, r"static int ptt_holds_background\(void\)\{") or ""
    if "if(g_ptt_lockout || !(g_ptt_busy_held || g_ptt_permit == 1u)) return 0;" not in hb:
        bad.append("panel.inc.c ptt_holds_background(): the hold is not bounded to a press PENDING a key (busy hold / permit) or "
                   "ignores the lockout — a stuck PA10 refuses every control over (rule 13)")
    if "if(!g_ptt_key_tx || g_sctcap) g_ptt_down = 0u;" not in mn:
        bad.append("main.c: the PTT poll publishes a stale press while it is off (`ptt off`, sctcap) (rule 13)")
    # rule 14: the permit belongs to a KEY: the key branch resets the press state when its over returns (an over that
    # ended on a release observed it itself; the poll may never see it before the next press)
    kb = mn[mn.find("int released = radio_over(&pol,"):][:2500] if "int released = radio_over(&pol," in mn else ""
    if "g_ptt_busy_held = 0u; g_ptt_was_held = 0u; g_ptt_permit = 0u;" not in kb:
        bad.append("main.c: the PTT key branch does not reset the permit / busy-hold state when its over returns — the next press of a "
                   "short tap inherits it and keys after a hold with NO permit (rule 14)")
    return bad


CRYPTO_12 = ("aesfh_cfg_digest", "hkdf_sha256", "aes256_init", "aes256_cmac", "sha256", "bp_blob")


def check_dig(store, render, main):
    """Rule 12 — the panel computes no crypto: the Plan ID row reads what the console thread published."""
    store, render, main = _code(store), _code(render), _code(main)
    bad = []
    d = body(store, r"static void bp_menu_digest\(char \*out\)")
    if d is None:
        return ["bandplan_store.inc.c: bp_menu_digest() not found (rule 12)"]
    for tok in CRYPTO_12:
        if re.search(r"\b%s\s*\(" % tok, d):
            bad.append("bp_menu_digest() calls %s() — the menu row runs on t_ui (460 B free): it must READ the published digest (rule 12)" % tok)
        if re.search(r"\b%s\s*\(" % tok, render):
            bad.append("menu_render.inc.c calls %s() — the menu paints on t_ui and computes no crypto (rule 12)" % tok)
    w = body(main, r"static char wait_key\(void\)\{") or ""
    if not re.search(r"\bbp_menu_digest_service\s*\(\s*g_menu_ms\s*\)\s*;", w):
        bad.append("main.c wait_key(): bp_menu_digest_service(g_menu_ms) is not run — the Plan ID row would never be computed (rule 12)")
    return bad


def load_dig():
    return tuple(open(fwsrc.path(k)).read() for k in ("bandplan_store.inc.c", "menu_render.inc.c", "main.c"))


def load_chan():
    return open(fwsrc.path("channels.inc.c")).read()


def selftest():
    p = load()
    if check(p):
        print("check_panel_thread selftest: the tree itself fails: %s" % check(p)); return 1
    muts = [
        ("UP/DOWN tunes from the keypad again", "chan_request_step(streq(name, \"UP\") ? 1 : -1);",
         "chan_step(streq(name, \"UP\") ? 1 : -1);"),
        ("ptt sim timed on k_ticks", "if((int32_t)(g_ptt_sim_until[i] - g_boot_ms) <= 0) continue;",
         "if((int32_t)(g_ptt_sim_until[i] - k_ticks) <= 0) continue;"),
        ("backlight activity stamped on DWT", "    g_bl_last_act = g_boot_ms;", "    g_bl_last_act = DWT_CYCCNT;"),
        ("backlight timeout measured on DWT", "if((uint32_t)(g_boot_ms - g_bl_last_act) >= g_bl_timeout_ms)",
         "if((uint32_t)((DWT_CYCCNT - g_bl_last_act) / CYCLES_PER_MS) >= g_bl_timeout_ms)"),
    ]
    bad = 0
    for name, a, b in muts:
        if a not in p:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        ok = bool(check(p.replace(a, b, 1)))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    # rule 10: the simulated-press schedule
    mtxt = open(fwsrc.path("main.c")).read()
    from gateproof import code_mutant              # code-anchored mutants (comments never anchor an injection)
    REL = r"g_ptt_lockout = 0;\s*(?P<x>g_ptt_busy_held = 0u;)"   # the release's own reset, after the lockout clear
    if check_sim(mtxt, p):
        print("check_panel_thread selftest: the tree itself fails rule 10: %s" % check_sim(mtxt, p)); return 1
    m10 = [   # (name, file, find, replace)
        ("rule 10 a press not bounded to the interlock", "m", "                if(ms > (uint32_t)MP_PA_INTERLOCK_S * 1000u) ms = (uint32_t)MP_PA_INTERLOCK_S * 1000u;", ""),
        ("rule 10 a gap not bounded", "m", "if(g > 60000u) g = 60000u;", ""),
        ("rule 10 the old schedule not cleared first", "m", "            g_ptt_sim_n = 0u;                                    /* the old schedule goes first", "            /* (cleared later)"),
        ("rule 10 the loop not bounded by PTT_SIM_N", "m", "for(int a = 2; a < argc && n < PTT_SIM_N; )", "for(int a = 2; a < argc; )"),
        ("rule 10 the reader never ends the schedule", "p", "        if(!live) g_ptt_sim_n = 0;", "        (void)live;"),
        ("rule 10 the reader walks past the array", "p", "i < n && i < PTT_SIM_N", "i < n"),
        ("rule 10 the reader's schedule end commented out", "p", "        if(!live) g_ptt_sim_n = 0;", "        // if(!live) g_ptt_sim_n = 0;"),
    ]
    for name, which, a, b in m10:
        src = mtxt if which == "m" else p
        if a not in src:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        mm, pm = (src.replace(a, b, 1), p) if which == "m" else (mtxt, src.replace(a, b, 1))
        ok = bool(check_sim(mm, pm))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    # rule 11: the busy hold
    if check_busy(mtxt):
        print("check_panel_thread selftest: the tree itself fails rule 11: %s" % check_busy(mtxt)); return 1
    m11 = [   # (name, find, replace) in main.c — each must make check_busy FAIL
        ("rule 11 the hold back on delivery recency", "    if(radio_rx_busy_press()) return 1;", "    if(radio_rx_call_active()) return 1;"),
        ("the press on the unbounded predicate", "    if(radio_rx_busy_press()) return 1;", "    if(radio_rx_busy()) return 1;"),
        ("rule 11 the button keys past the hold", "&& !g_ptt_lockout && ptt_busy_gate() && ptt_permit_gate()){", "&& !g_ptt_lockout){"),
        ("the hold's evidence a second copy", "    return ptt_chan_busy();\n}", "    return radio_rx_busy_press();\n}"),
        ("an echo keys with Busy Hold off", "if(!(bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr) || g_echo_tx)) return 0;", "if(!bfh_flag_of(g_ptt_busy, g_ptt_busy_ovr)) return 0;"),
        ("a held echo press beeps the bystander", "        if(g_echo_tx){ echo_press_back(); return 0; }", "        "),
        ("rule 11 B3 the talk-permit wait unbounded", "        if((uint32_t)(k_ticks - g_ptt_permit_t0) < PTT_PERMIT_MAX_MS) return 0;\n", "        return 0;\n"),
        ("rule 11 B3 a release keeps the old permit", "g_ptt_was_held = 0u; g_ptt_permit = 0u;", "g_ptt_was_held = 0u;"),
        ("rule 11 the release reset commented out", mtxt, code_mutant(mtxt, REL, "// g_ptt_busy_held = 0u;")),
        ("rule 11 a release does not end a held press", mtxt, code_mutant(mtxt, REL, "")),
    ]
    for name, a, b in m11:
        if a not in mtxt:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        ok = bool(check_busy(mtxt.replace(a, b, 1)))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    c = load_chan()
    a = "    int n = g_chan_pending; g_chan_pending = 0;"
    if a not in c:
        print("  %-40s -> MUTANT DID NOT APPLY" % "chan_service RMW"); bad += 1
    else:
        mc = c.replace("    uint32_t pm = mon_irq_save();\n" + a, "    while(g_chan_pending > 0){ g_chan_pending--; chan_step(+1); }\n" + a, 1)
        ok = bool(check(p, mc)) and not check(p, c)
        print("  %-40s -> %s" % ("chan_service RMW", "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    f = load_465()
    if check_465(f):
        print("check_panel_thread selftest: the tree itself fails rules 5-9: %s" % check_465(f)); return 1
    relay_end = "        wdt_kick();\n    }\n    /* RADIO-LOOP-END tx_relay */"
    fm_end = "        wdt_kick();\n        rf_msdelay(10);\n    }\n    /* RADIO-LOOP-END fm_tx */"
    m465 = [   # (name, file, find, replace) — each must make check_465 FAIL
        ("the relay paints again", "mode_dmr.inc.c", relay_end, relay_end.replace("wdt_kick();", "ui_tick(); wdt_kick();", 1)),
        ("the relay prints a dot again", "mode_dmr.inc.c", relay_end, relay_end.replace("wdt_kick();", "putc_('.'); wdt_kick();", 1)),
        ("the relay end marker deleted", "mode_dmr.inc.c", "    /* RADIO-LOOP-END tx_relay */\n", "\n"),
        ("the FM loop prints again", "mode_fm.inc.c", fm_end, fm_end.replace("wdt_kick();", "puts_(\"x\"); wdt_kick();", 1)),
        ("the listen paints again", "mode_dmr.inc.c", "    g_dmr_rxms = elapsed;", "    g_dmr_rxms = elapsed; ui_tick();"),
        ("ui_tick lost its owner guard", "ui_tick.inc.c", "    if (!ui_panel_mine()) { g_ui_offthread++; return; }", ""),
        ("menu_paint_now lost its guard", "menu_render.inc.c", "    if (!ui_panel_mine()) { g_ui_offthread++; return; }", ""),
        ("idle loop scans with the kernel up", "main.c", "if(!k_started) km_tick_1ms();", "km_tick_1ms();"),
        ("idle loop paints with the kernel up", "main.c", "if(!k_started && g_dash_idle", "if(g_dash_idle"),
        ("heartbeat paints with the kernel up", "audio.inc.c", "if(!k_started) ui_tick();", "ui_tick();"),
        ("ui_gather runs the park restore", "ui_tick.inc.c", "(bfh_cfg() && !pair_hop_parked_peek())", "bfh_enabled()"),
        ("Radio Check paints from the console", "ping_wire.inc.c", "menu_view_repaint();   /* show", "menu_paint_now();   /* show"),
    ]
    for name, fn, a, b in m465:
        if a not in f[fn]:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        g = dict(f); g[fn] = f[fn].replace(a, b, 1)
        ok = bool(check_465(g))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    # rules 11b/12/13
    srcs = {k: open(fwsrc.path(k)).read() for k in ("mode_dmr.inc.c", "misc_cmds.inc.c", "panel.inc.c", "main.c")}
    a4 = lambda d: check_b38(d["mode_dmr.inc.c"], d["misc_cmds.inc.c"], d["panel.inc.c"], d["main.c"])
    if a4(srcs):
        print("check_panel_thread selftest: the tree itself fails the rules: %s" % a4(srcs)); return 1
    m38 = [   # (name, file, find, replace)
        ("the transaction unbounded", "mode_dmr.inc.c", "    if(g_mode != MODE_DMR || (uint32_t)(k_ticks - g_dmr_rxtrans_ms) >= RX_TRANS_BUSY_MAX_MS) return 0;\n", "\n"),
        ("11c the press counts a bare 0x0c", "mode_dmr.inc.c", "|| radio_carrier_confirmed() || radio_rx_trans_busy(); }",
         "|| radio_carrier_recent() || radio_rx_trans_busy(); }"),
        ("11c confirmation ignores the source", "mode_dmr.inc.c", "return radio_carrier_recent() && !(g_svc_csrc == 1u && g_svc_ccode == 0x0Cu); }",
         "return radio_carrier_recent(); }"),
        ("11c the onset state holds the press", "mode_dmr.inc.c", "    return g_dmr_rxtrans == 2u;", "    return g_dmr_rxtrans != 0u;"),
        ("11c the NEW_EVENT stamp loses its code", "mode_dmr.inc.c", "g_svc_carrier_arm++; g_svc_csrc = 1; g_svc_ccode = ev; }",
         "g_svc_carrier_arm++; g_svc_csrc = 1; }"),
        ("11c the re-arm guard drops the 0x0c", "mode_dmr.inc.c", "static int radio_rx_busy(void){ return radio_rx_call_active() || radio_carrier_recent() ||",
         "static int radio_rx_busy(void){ return radio_rx_call_active() || radio_carrier_confirmed() ||"),
        ("the leave keeps the transaction", "mode_dmr.inc.c", srcs["mode_dmr.inc.c"],
         code_mutant(srcs["mode_dmr.inc.c"], r"g_dmr_rxtrans = 0;", "", scope=r"static void dmr_drv_rx_leave\s*\(")),
        ("pa safe keeps the schedule", "misc_cmds.inc.c", "        g_ptt_sim_n = 0u; g_ptt_lockout = 1u; g_ptt_rel = 0u;", "        g_ptt_lockout = 1u; g_ptt_rel = 0u;"),
        ("dmr2 stop keeps the schedule", "mode_dmr.inc.c", "        g_ptt_sim_n = 0u; g_ptt_lockout = 1u; g_ptt_rel = 0u;", "        g_ptt_lockout = 1u; g_ptt_rel = 0u;"),
        ("the hold ignores the lockout", "panel.inc.c", "    if(g_ptt_lockout || !(g_ptt_busy_held || g_ptt_permit == 1u)) return 0;", "    if(!(g_ptt_busy_held || g_ptt_permit == 1u)) return 0;"),
        ("the hold on g_ptt_down alone", "panel.inc.c", "    if(g_ptt_lockout || !(g_ptt_busy_held || g_ptt_permit == 1u)) return 0;", "    if(g_ptt_lockout) return 0;"),
        ("a stale press while the poll is off", "main.c", "if(!g_ptt_key_tx || g_sctcap) g_ptt_down = 0u;", "if(0) g_ptt_down = 0u;"),
        ("the permit kept across a key", "main.c", "                    g_ptt_busy_held = 0u; g_ptt_was_held = 0u; g_ptt_permit = 0u;\n#endif",
         "#endif"),
    ]
    for name, fn, a, b in m38:
        if a not in srcs[fn]:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        d = dict(srcs); d[fn] = d[fn].replace(a, b, 1)
        ok = bool(a4(d))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    # rule 12: the panel computes no crypto
    st, rd, mn = load_dig()
    if check_dig(st, rd, mn):
        print("check_panel_thread selftest: the tree itself fails rule 12: %s" % check_dig(st, rd, mn)); return 1
    m12 = [   # (name, which, find, replace)
        ("rule 12 the row computes the digest again", 0, "    const uint32_t d = g_bp_dig_pub;",
         "    uint8_t bl[8]; aesfh_cfg_digest(bl, ckey(), 0u, bl, 0u); const uint32_t d = g_bp_dig_pub;"),
        ("rule 12 the menu renderer hashes", 1, "    case INF_PLAN_DIGEST: bp_menu_digest(buf); return buf;",
         "    case INF_PLAN_DIGEST: sha256(0, 0, (uint8_t *)buf); return buf;"),
        ("rule 12 the service is not run", 2, "            bp_menu_digest_service(g_menu_ms);", "            (void)0;"),
    ]
    for name, w, a, b in m12:
        src = [st, rd, mn]
        if a not in src[w]:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        src[w] = src[w].replace(a, b, 1)
        ok = bool(check_dig(*src))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    n = len(muts) + len(m10) + len(m11) + 1 + len(m465) + len(m38) + len(m12)
    print("check_panel_thread selftest: %s" % ("PASS (%d mutants caught)" % n if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    b = check(load(), load_chan()) + check_465(load_465()) + check_sim(open(fwsrc.path("main.c")).read(), load())   # rule 10
    b += check_busy(open(fwsrc.path("main.c")).read())                                                  # rule 11
    b += check_b38(*(open(fwsrc.path(k)).read() for k in ("mode_dmr.inc.c", "misc_cmds.inc.c", "panel.inc.c", "main.c")))   # rules 11b/12/13
    b += check_dig(*load_dig())                                                                                   # rule 12
    for x in b:
        print("  " + x)
    print("check_panel_thread: %s" % ("PASS — the keypad requests channel steps; the backlight times on g_boot_ms; "
                                      "the radio loops do radio work only; the `ptt sim` schedule is bounded (rule 10); the busy hold defers on the call onset (rule 11); the panel computes no crypto (rule 12)" if not b else "FAIL"))
    sys.exit(1 if b else 0)

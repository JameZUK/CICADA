#!/usr/bin/env python3
"""Gate the UI/front-panel RX path against the console RX path so setup cannot land on only one.

THE DEFECT CLASS (R-U1). If per-arm setup (aesfh_voice_rx_start(), say) has its one call site inside the `dmr2 rx`
CONSOLE listen, the background path a boot-armed / front-panel radio actually runs (radio_rx_service(), which drives
dmr_rx_tick() directly) reaches the AES decrypt with a g_vrx that was never started (seed = NULL, local_slot = 0,
comfort_run = 0): AES can never work from the button, while every figure measured through the console looks fine. No
gate, bench recipe or host test that drives the console can see it; pressing PTT does.

WHAT IT CHECKS — for ONE RX loop: the background service is the only receiver, and `dmr2 rx` (dmr_listen) is a view
onto it.
  RULE 1  dmr_rx_tick() has exactly ONE call site in any unit, inside radio_rx_service(), and the service still runs the
          per-arm SETUP (dmr_rx_crypto_arm + dmr_rx_state_reset).
  RULE 2  the console listen dmr_listen() exists and ARMS NOTHING: no dmr_rx_tick, no crypto arm, no state reset, no
          DMR entry -- a listen that armed would again measure something the button never runs. dmr_drv_rx_run() must
          not exist (the retired second loop).
  RULE 3  the crypto-arm primitives have exactly ONE call site each, inside the shared helper -- so a second copy
          cannot reappear on one path only.
  RULE 4  THE TX SIDE OF THE SAME RULE: a DMR voice over is keyed in exactly ONE place, dmr_over() (mode_dmr.inc.c).
          DMR_DRIVER.tx_key/tx_sustain are called nowhere else in any unit, and tx_unkey only there plus the declared
          DATA-call site. Separate key-down sequences (button, dmr2 tx, walkie, walkone) disagree on the pre-key entry
          and the re-arm, so the bench measures `dmr2 tx` while the button keys a bare carrier on a stale SCT.
  RULE 5  EVERY MODE, ONE DISPATCH: the front-panel poll (main.c) keys ONLY through radio_over() (mode_fm.inc.c) -- no
          rf_tx_carrier / dmr_over / fm_over of its own -- and the analog over body fm_over_impl() is called only by
          fm_over() (the console's `hw atx`) and radio_over() (the button). A button branch that keys rf_tx_carrier
          directly has no SCT TX state and its own auto-off, beside `hw atx`'s full mode entry per key: two FM
          key-downs, neither stock's.

  RULE 6  EVERY MODE SWITCH, ONE FUNCTION: radio_mode_entry() (engine.inc.c) is called only by hw_set_mode() — the
          switch the menu, `hw mode` and the boot use. An open-coded `mon_set_mode(m); radio_mode_entry(m);` sets the
          mode first, so dmr_drv_arm reads from_analog = 0, an FM->DMR switch skips the receiver idle and the SCT goes
          silent and asks for a reset (E-0202 B4) — and it runs without g_bus.

  RULE 7  ONE PLAN EDIT, ONE PLAN SAVE: the plan edits bp_ed_add/set/on/del (bandplan.inc.c) are called only inside
          plan_ed_apply(), and plan_ed_apply() only inside plan_edit() (both plan_edit.inc.c: the dispatcher exists so
          the live plan is edited inside plan_edit's g_bus span, #179), and plan_edit() / plan_save_bumped() are what the console's `plan` (cmd_plan)
          and the menu's Hop Plan page (plan_menu.inc.c) both call. The page reaches the store only through
          plan_save_bumped() — never bandplan_save() itself — so a menu edit bumps the version exactly as a `plan save`
          does, and a peer with the same version and different ranges cannot exist.
  RULE 8  ONE PLAN SEND: the console's `plan push` (cmd_plan) and the Hop Plan page's Send to Net (PLAN_MENU_NET_SEND)
          both REQUEST the send through bpw_net_request(), and bpw_service keys it: the advert, then the chunks. cmd_plan
          calls no bpw_push / bpw_push_to of its own. A peer takes chunks only for a version an advert announced, so the
          console's bare push (2026-12-03) was heard whole by two members and applied by none, while the page converged.

Prove it: `python3 check_ui_console_parity.py --selftest` (gateproof: each rule's fault must be caught).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
MODE_DMR = fwsrc.path("mode_dmr.inc.c")

LISTEN_FN  = "dmr_listen"          # the `dmr2 rx` console listen -- a VIEW onto the service
SERVICE_FN = "radio_rx_service"    # the background service: the ONLY RX loop
RETIRED_FN = "dmr_drv_rx_run"      # the retired second RX loop (must not exist)
TICK_FN    = "dmr_rx_tick"

# RULE 1: per-arm setup the service must run.
SHARED_SETUP = ("dmr_rx_crypto_arm", "dmr_rx_state_reset")
# RULE 2: what a listen must never do (each would make it a second RX path again).
LISTEN_FORBIDDEN = (TICK_FN, "dmr_rx_crypto_arm", "dmr_rx_state_reset", "dmr_drv_enter", "dmr_drv_arm",
                    "dmr_drv_rearm", "run_table")   # the arm body + the post-TX re-arm are arms too

# RULE 3: primitives that must live in exactly one place, and where.
SINGLE_SITE = {
    "aesfh_voice_rx_start": "dmr_rx_crypto_arm",
    "aesfh_lc_pi_reset":    "dmr_rx_crypto_arm",
    "lc77_census_reset":    "dmr_rx_crypto_arm",
}

KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "do", "else"}

# RULE 4: the ONE voice-over function and the declared exceptions (function -> reason).
TX_OVER_FN = "dmr_over"
TX_EXTRA = {   # (driver method) -> {function allowed to call it besides dmr_over: reason}
    "tx_unkey": {"ctlb_tx_over": "the DATA call (control transport): data_key + un-key, no voice sustain -- "
                                 "a different call type, not a second voice over. Renamed from "
                                 "ctlb_tx_message, which is now a thin wrapper; the one keyer also airs "
                                 "the ARQ Response (a data-call header, not a voice over)"},
}
MONDIR = fwsrc.MON
# RULE 5: key-down entry points the front-panel poll (main.c) must NOT call itself.
BUTTON_FORBIDDEN = ("rf_tx_carrier", "rf_tx_timed", "dmr_over", "fm_over", "fm_over_impl", "hw_apply")


def strip_comments(t):
    out, i, n = [], 0, len(t)
    while i < n:
        if t.startswith("/*", i):
            j = t.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append("".join(c if c == "\n" else " " for c in t[i:j])); i = j
        elif t.startswith("//", i):
            j = t.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        else:
            out.append(t[i]); i += 1
    return "".join(out)


def body_of(src, fn):
    """The function body from its opening brace to the matching close."""
    m = re.search(r"^static\s+[\w\s\*]+?\b%s\s*\([^)]*\)\s*\{" % re.escape(fn), src, re.M)
    if not m:
        return None
    i, depth = m.end(), 1
    while i < len(src) and depth:
        if src[i] == "{": depth += 1
        elif src[i] == "}": depth -= 1
        i += 1
    return src[m.end():i - 1]


def calls_in(text):
    return {c for c in re.findall(r"\b([a-zA-Z_]\w*)\s*\(", text) if c not in KEYWORDS}


def call_sites(units, name):
    """(file, enclosing function) for every CALL of `name` in the units: comments and string literals blanked, the
    definition and forward declarations skipped. The enclosing function is the last `static ... f(...) {` before it."""
    out = []
    for f in units:
        t = strip_comments(open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
        t = re.sub(r'"(?:[^"\\\n]|\\.)*"', lambda m: '"' + " " * (len(m.group(0)) - 2) + '"', t)
        for m in re.finditer(r"\b%s\s*\(" % re.escape(name), t):
            line = t[t.rfind("\n", 0, m.start()) + 1: t.find("\n", m.start())]
            if re.match(r"\s*static\s+[\w\s\*]+?\b%s\s*\(" % re.escape(name), line):
                continue
            fm = None
            for fm in re.finditer(r"^(?:__attribute__\s*\(\([^)]*\)\)\s*)?static\s+[\w\s\*]+?\b(\w+)\s*\([^;{]*\)\s*\{",
                                  t[:m.start()], re.M):
                pass
            out.append((f, fm.group(1) if fm else "<file scope>"))
    return out


def main():
    raw = open(MODE_DMR, encoding="utf-8").read()
    src = strip_comments(raw)
    bad = []

    svc = body_of(src, SERVICE_FN)
    lis = body_of(src, LISTEN_FN)
    if svc is None: bad.append("cannot find %s() -- gate cannot run, so it must not pass" % SERVICE_FN)
    if lis is None: bad.append("cannot find %s() -- the console listen is gone; gate cannot run" % LISTEN_FN)
    if bad:
        print("check_ui_console_parity FAILED:"); [print("   " + b) for b in bad]; return 1

    # RULE 1 -- one RX loop, and it runs the per-arm setup
    units = [f for f in fwsrc.names() if f.endswith(".inc.c") or f == "main.c"]
    tick_sites = []
    for f in units:
        t = strip_comments(open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
        # string literals too (R-C5): voice.inc.c's profiler label "dmr_rx_tick(total)" is text, not a call
        t = re.sub(r'"(?:[^"\\\n]|\\.)*"', lambda m: '"' + " " * (len(m.group(0)) - 2) + '"', t)
        for m in re.finditer(r"\b%s\s*\(" % TICK_FN, t):
            line = t[t.rfind("\n", 0, m.start()) + 1: t.find("\n", m.start())]
            if re.match(r"\s*(?:__attribute__\s*\(\([^)]*\)\)\s*)?static\s+void\s+%s\s*\(" % TICK_FN, line):
                continue                     # the definition (noinline) / a forward declaration
            head = t[:m.start()]
            fm = None
            for fm in re.finditer(r"^(?:__attribute__\s*\(\([^)]*\)\)\s*)?static\s+[\w\s\*]+?\b(\w+)\s*\([^;{]*\)\s*\{", head, re.M):
                pass
            tick_sites.append((f, fm.group(1) if fm else "<file scope>"))
    if tick_sites != [("mode_dmr.inc.c", SERVICE_FN)]:
        bad.append("%s() must have exactly ONE call site, inside %s() -- found %s. A second caller is a second "
                   "RX loop: the bench would measure a path the button never runs."
                   % (TICK_FN, SERVICE_FN, ", ".join("%s:%s()" % x for x in tick_sites) or "none"))
    # the setup must sit on the TAKEOVER edge (the service's first pass over a freshly armed receiver) --
    # "called somewhere in the service" is too weak: it also calls both at the per-call re-arm and the
    # pairing re-arm, so dropping the takeover call would still pass (found by this gate's own injection).
    tk = re.search(r"if\s*\(\s*!\s*g_radio_rx_ready\s*\)\s*\{([^{}]*)\}", svc)
    tcalls = calls_in(tk.group(1)) if tk else set()
    for fn in SHARED_SETUP:
        if fn not in tcalls:
            bad.append("%s() is NOT called on %s()'s takeover edge (if(!g_radio_rx_ready){...}). Without it "
                       "the front panel would run the RX path without this setup." % (fn, SERVICE_FN))

    # RULE 2 -- the listen arms nothing; the retired loop stays retired
    lcalls = calls_in(lis) | ({"dmr_drv_enter"} if re.search(r"\bDMR_DRIVER\s*\.\s*enter\s*\(", lis) else set())
    for fn in LISTEN_FORBIDDEN:
        if fn in lcalls:
            bad.append("%s() calls %s() -- the console listen must be a VIEW onto the service, not a second "
                       "receiver that arms/ticks on its own." % (LISTEN_FN, fn))
    if re.search(r"\b%s\s*\(" % RETIRED_FN, src):
        bad.append("%s() is back -- the console's own RX loop is retired; the service is the only one."
                   % RETIRED_FN)

    # RULE 3 -- the crypto primitives live in exactly one place
    for prim, owner in sorted(SINGLE_SITE.items()):
        sites = [m.start() for m in re.finditer(r"\b%s\s*\(" % re.escape(prim), src)]
        if len(sites) != 1:
            bad.append("%s() has %d call site(s); it must have exactly ONE, inside %s(). A second copy "
                       "is how a path gets setup the other path does not." % (prim, len(sites), owner))
            continue
        ob = body_of(src, owner)
        if ob is None or not re.search(r"\b%s\s*\(" % re.escape(prim), ob):
            bad.append("%s()'s only call site is NOT inside %s()." % (prim, owner))

    # RULE 4 -- one DMR voice over
    units = [f for f in fwsrc.names() if f.endswith(".inc.c") or f == "main.c"]
    if src.find("static void %s(" % TX_OVER_FN) < 0:
        bad.append("%s() not found in mode_dmr.inc.c -- the one DMR voice over is gone" % TX_OVER_FN)
    for f in units:
        t = strip_comments(open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
        for m in re.finditer(r"\bDMR_DRIVER\s*\.\s*(tx_key|tx_sustain|tx_unkey)\s*\(", t):
            meth = m.group(1)
            # the enclosing function: the nearest preceding column-0 `static ... name(` definition
            head = t[:m.start()]
            fm = None
            for fm in re.finditer(r"^static\s+[\w\s\*]+?\b(\w+)\s*\([^;{]*\)\s*\{", head, re.M):
                pass
            fn = fm.group(1) if fm else "<file scope>"
            if fn == TX_OVER_FN and f == "mode_dmr.inc.c":
                continue
            if fn in TX_EXTRA.get(meth, {}):
                continue
            bad.append("%s: %s() calls DMR_DRIVER.%s -- a DMR voice over must go through %s() so the button "
                       "and the console key the SAME sequence. Call dmr_over() with a policy." %
                       (f, fn, meth, TX_OVER_FN))
    for f in units:
        t = strip_comments(open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
        for m in re.finditer(r"\bdmr_drv_tx_(key|sustain|unkey)\s*\(", t):
            line = t[t.rfind("\n", 0, m.start()) + 1: t.find("\n", m.start())]
            if re.match(r"\s*static\s+void\s+dmr_drv_tx_", line):
                continue
            bad.append("%s: a direct dmr_drv_tx_%s() call bypasses DMR_DRIVER and %s()" % (f, m.group(1), TX_OVER_FN))

    # RULE 5 -- the button keys every mode through radio_over(); one FM over body
    mt = strip_comments(open(fwsrc.path("main.c"), encoding="utf-8", errors="replace").read())
    if not re.search(r"\bradio_over\s*\(", mt):
        bad.append("main.c: the front-panel poll no longer calls radio_over() -- the button must key the current "
                   "mode's over through the one dispatch")
    for m in re.finditer(r"\b(%s)\s*\(" % "|".join(BUTTON_FORBIDDEN), mt):
        bad.append("main.c calls %s() -- the button must key only through radio_over(), so it runs the same over "
                   "as the console" % m.group(1))
    for f in units:
        t = strip_comments(open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
        for m in re.finditer(r"\bfm_over_impl\s*\(", t):
            line = t[t.rfind("\n", 0, m.start()) + 1: t.find("\n", m.start())]
            if re.match(r"\s*(__attribute__\s*\(\([^)]*\)\)\s*)?static\s+int\s+fm_over_impl\s*\(", line):
                continue
            head = t[:m.start()]
            fm = None
            for fm in re.finditer(r"^static\s+[\w\s\*]+?\b(\w+)\s*\([^;{]*\)\s*\{", head, re.M):
                pass
            fn = fm.group(1) if fm else "<file scope>"
            if f == "mode_fm.inc.c" and fn in ("fm_over", "radio_over"):
                continue
            bad.append("%s: %s() calls fm_over_impl() -- an analog over must go through fm_over() or radio_over()"
                       % (f, fn))

    # RULE 6 -- every mode switch goes through hw_set_mode(); radio_mode_entry() has that ONE caller
    entry_sites = []
    for f in units:
        t = strip_comments(open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
        t = re.sub(r'"(?:[^"\\\n]|\\.)*"', lambda m: '"' + " " * (len(m.group(0)) - 2) + '"', t)
        for m in re.finditer(r"\bradio_mode_entry\s*\(", t):
            line = t[t.rfind("\n", 0, m.start()) + 1: t.find("\n", m.start())]
            if re.match(r"\s*static\s+int\s+radio_mode_entry\s*\(", line):
                continue                     # the definition / its forward declaration
            head = t[:m.start()]
            fm = None
            for fm in re.finditer(r"^(?:__attribute__\s*\(\([^)]*\)\)\s*)?static\s+[\w\s\*]+?\b(\w+)\s*\([^;{]*\)\s*\{", head, re.M):
                pass
            entry_sites.append((f, fm.group(1) if fm else "<file scope>"))
    if entry_sites != [("engine.inc.c", "hw_set_mode")]:
        bad.append("radio_mode_entry() must have exactly ONE call site, inside hw_set_mode() (engine.inc.c) -- found %s. "
                   "A second caller is a second mode switch: `ptt arm`'s open-coded one set the mode first and skipped "
                   "#352's FM->DMR receiver idle" % entry_sites)

    # RULE 7 -- one plan edit, one plan save: the console's `plan` and the menu's Hop Plan page share them
    for ed in ("bp_ed_add", "bp_ed_set", "bp_ed_on", "bp_ed_del"):
        sites = call_sites(units, ed)
        if not sites or any(s_ != ("plan_edit.inc.c", "plan_ed_apply") for s_ in sites):
            bad.append("%s() must be called only inside plan_ed_apply() (plan_edit.inc.c) -- found %s. A second caller is a "
                       "second plan edit that skips the hop-counter reset the console's and the menu's edits share" % (ed, sites))
    # plan_ed_apply() is plan_edit()'s dispatcher (#179: it edits the live plan inside plan_edit's g_bus span) -- a caller
    # outside plan_edit() is the same second edit one step removed
    da = call_sites(units, "plan_ed_apply")
    if not da or any(s_ != ("plan_edit.inc.c", "plan_edit") for s_ in da):
        bad.append("plan_ed_apply() must be called only inside plan_edit() (plan_edit.inc.c) -- found %s. A second caller "
                   "is a second plan edit (no draft hold, no g_bus span, no re-land)" % (da,))
    for fn_name, need in (("plan_edit", {"cmd_plan", "plan_menu_apply"}),
                          ("plan_save_bumped", {"cmd_plan", "plan_menu_apply", "plan_menu_service"})):
        callers = {fn for _, fn in call_sites(units, fn_name)}
        if not need <= callers:
            bad.append("%s() is not called by %s -- the console and the Hop Plan page must use the SAME edit and save "
                       "(R-U1); callers found %s" % (fn_name, sorted(need - callers), sorted(callers)))
    pm_saves = [s_ for s_ in call_sites(units, "bandplan_save") if s_[0] == "plan_menu.inc.c"]
    if pm_saves:
        bad.append("plan_menu.inc.c calls bandplan_save() directly (%s): the page saves only through plan_save_bumped(), "
                   "or a menu edit is stored under the version the net already has" % pm_saves)

    # RULE 8 -- one plan send: `plan push` and the page's Send to Net are the same request, keyed by bpw_service
    if "cmd_plan" not in {fn for _, fn in call_sites(units, "bpw_net_request")}:
        bad.append("cmd_plan does not call bpw_net_request(): the console's `plan push` must be the Hop Plan page's Send to "
                   "Net (R-U1) -- the advert, then the chunks, keyed by bpw_service")
    own = [s_ for fn_ in ("bpw_push", "bpw_push_to", "bpw_push_of") for s_ in call_sites(units, fn_) if s_[1] == "cmd_plan"]
    if own:
        bad.append("cmd_plan sends plan chunks itself (%s): with no advert ahead of them every peer drops them "
                   "(ver != g_bpw_ver), and they key outside bpw_service's bracket" % own)
    pm = strip_comments(open(fwsrc.path("plan_menu.inc.c"), encoding="utf-8").read())
    if not re.search(r"#define\s+PLAN_MENU_NET_SEND\(\)\s+bpw_net_request\(\)\s*$", pm, re.M):
        bad.append("plan_menu.inc.c: PLAN_MENU_NET_SEND() is not bpw_net_request() -- the page's Send to Net must be the "
                   "request `plan push` makes")
    if not {fn for _, fn in call_sites(["plan_menu.inc.c"], "PLAN_MENU_NET_SEND")} >= {"plan_menu_apply"}:
        bad.append("plan_menu_apply() no longer sends through PLAN_MENU_NET_SEND()")

    if bad:
        print("check_ui_console_parity FAILED:")
        for b in bad: print("   " + b)
        return 1

    print("UI/console RX parity: ONE RX loop (%s is the only %s caller, runs %d shared setup call(s)); "
          "%s arms nothing; %d crypto primitive(s) single-sited in %s"
          % (SERVICE_FN, TICK_FN, len(SHARED_SETUP), LISTEN_FN, len(SINGLE_SITE), "dmr_rx_crypto_arm"))
    print("UI/console TX parity: every DMR voice over is keyed by %s() (RULE 4); the button keys every mode "
          "through radio_over() and the FM over has one body (RULE 5); every mode switch is hw_set_mode() (RULE 6)" % TX_OVER_FN)
    print("UI/console plan parity: bp_ed_* only inside plan_ed_apply(), which only plan_edit() calls; `plan` and the Hop Plan page share plan_edit() and "
          "plan_save_bumped() (RULE 7); `plan push` and Send to Net are one request, bpw_net_request() (RULE 8)")
    return 0


def selftest():
    import gateproof
    return gateproof.prove(__file__, [
        ("RULE 1: a shared RX setup call dropped from the service", "mode_dmr.inc.c",
         "                           g_rxready_arm_n++;\n                           dmr_rx_state_reset();\n",
         "                           g_rxready_arm_n++;\n"),   # anchored after the arm counters and the gates'
                                                               # re-check; the reset (and the crypto arm) run under the
                                                               # bus
        ("RULE 1/2: the console listen ticks the RX itself again", "mode_dmr.inc.c",
         "        if(elapsed_ms_step(&last, &elapsed) >= c->hold_ms) break;",
         "        if(elapsed_ms_step(&last, &elapsed) >= c->hold_ms) break; dmr_rx_tick();"),
        ("RULE 2: the console listen arms crypto again", "mode_dmr.inc.c",
         "    g_cd_0c_first_ms = 0;", "    g_cd_0c_first_ms = 0; dmr_rx_crypto_arm();"),
        ("RULE 4: a second voice key-down (dmr2 tx keys directly again)", "mode_dmr.inc.c",
         "          dmr_over(&c, &pol); }", "          dmr_over(&c, &pol); DMR_DRIVER.tx_key(&c); }"),
        ("RULE 4: the button dispatch calls the driver directly", "mode_fm.inc.c",
         "        dmr_over(&tx, p);", "        DMR_DRIVER.tx_sustain(&tx);"),
        ("RULE 5: the button keys a bare carrier again", "main.c",
         "int released = radio_over(&pol, clamp_keydown(g_pttp_secs) * 1000u);",
         "int released = 0; rf_tx_carrier(g_cur_khz, 0, 1);"),
        ("RULE 5: a second FM key-down calls the over body", "engine.inc.c",
         "          fm_over(khz, secs * 1000u, &pol); }", "          (void)fm_over_impl(khz, secs * 1000u, &pol); }"),
        ("RULE 7: the page edits the plan itself, around plan_edit", "plan_menu.inc.c",
         "    case ACT_PLAN_DEL:  e = plan_edit(PLAN_ED_DEL, i, 0); break;",
         "    case ACT_PLAN_DEL:  e = bp_ed_del(&g_bp, i); break;"),
        ("RULE 7: the page saves without the version bump", "plan_menu.inc.c",
         "    int s = plan_save_bumped();\n    if (s == PLAN_SAVE_OK) { g_pm_dirty = 0u; return; }",
         "    int s = bandplan_save() ? PLAN_SAVE_OK : PLAN_SAVE_FAIL;\n    if (s == PLAN_SAVE_OK) { g_pm_dirty = 0u; return; }"),
        ("RULE 7: the console keeps its own copy of the add", "bandplan_store.inc.c",
         "        int e = plan_edit(PLAN_ED_ADD, 0u, &r);",
         "        int e = bp_ed_add(&g_bp, &r);"),
        ("RULE 7: the page calls the edit's dispatcher itself, around plan_edit (#179)", "plan_menu.inc.c",
         "    case ACT_PLAN_DEL:  e = plan_edit(PLAN_ED_DEL, i, 0); break;",
         "    case ACT_PLAN_DEL:  e = plan_ed_apply(&g_bp, PLAN_ED_DEL, i, 0); break;"),
        ("RULE 8: the console sends the chunks itself again (no advert)", "bandplan_store.inc.c",
         "        if(!bpw_net_request()){", "        if(!bpw_push_to(0u)){"),
        ("RULE 8: the page's Send to Net keys its own pair", "plan_menu.inc.c",
         "#define PLAN_MENU_NET_SEND() bpw_net_request()", "#define PLAN_MENU_NET_SEND() (bpw_advert() && bpw_push_to(0u))"),
        ("RULE 6: `ptt arm` open-codes the mode switch again", "main.c",
         "                int r = hw_set_mode(g_pttp_mode);",
         "                mon_set_mode(g_pttp_mode); int r = radio_mode_entry(g_pttp_mode);"),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

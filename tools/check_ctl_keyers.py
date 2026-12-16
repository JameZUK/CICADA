#!/usr/bin/env python3
"""check_ctl_keyers — WHO may key a control burst: a ratchet on the units that call the send entry points.

Separate units growing their own control-burst keyers each get a different part wrong: a menu Pairing keyed from
settings_drain() with no bus; a joiner's REPLY keyed from radio_rx_service — the 2 KB RTOS service thread — with no
standoff, then forcing a full cold re-entry; a menu airing an offer once where the console repeats it. ctl_xch.inc.c is
the one keyer for control EXCHANGES, bracketed by ctlb_key_begin/end. This gate keeps it that way:

  1. The set of units that call ctlb_tx_message / _at / _step, ctlb_tx_over or ctlb_send_arq must be a
     SUBSET of ALLOWED below. A new unit keying directly fails the build. Each entry says why it is there;
     shrink the list when a unit moves onto ctl_xch, and never grow it without a reason written beside the name.
  2. pair_wire, ping_wire, timesync_wire and mode_dmr (the RX service) must key NOTHING.
  3. In ctl_xch.inc.c the send call sits BETWEEN ctlb_key_begin() and ctlb_key_end() (the bus + the
     PTT/received-call standoff).
  4. main.c's idle tick calls xch_service() — an engine nobody runs keys nothing and fails silently.
  5. ctlm_deliver() — the trust boundary + every handler (SPAKE2, flash writes, the plan adoption) — is called from the
     CONSOLE thread only: main.c's idle tick and dmr_listen()'s loop. Run from the RX service tick, on t_service, it
     would race the console's pair_service.

Why a NEW gate (R-S5): check_bandplan_wire pins the key-bracket BODY for the band-plan keyer, and
check_call_actions forbids the call FSM from keying; neither answers "which units may key at all".
Matching is on CODE only (comments and strings stripped) and on TOKENS (\\bname\\s*\\(), never substrings
(R-C5). `--selftest` reintroduces each defect on a copy of the tree (R-C3).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
SEND = re.compile(r"\b(ctlb_tx_message(?:_at|_step|_pl1)?|ctlb_tx_over|ctlb_send_arq)\s*\(")

ALLOWED = {
    "ctl_burst_tx.inc.c":  "the transport itself: the send entry points + stock's ARQ (Response, resends)",
    "ctl_xch.inc.c":       "THE keyer for control exchanges: pairing, Radio Check, time sync",
    "ctl_msg.inc.c":       "`ctl send` — a console command, under the repl's bus",
    "ctl_bulk.inc.c":      "`ctl bulk tx` (#129) — the bulk-transport loss measurement, a console command under the repl's "
                           "bus like `ctl send`; the pairing's own bulk airs as a ctl_xch job",
    "bandplan_wire.inc.c": "plan advert/handover — bpw_service, bracketed by bpw_key_begin (check_bandplan_wire)",
    "phonebook.inc.c":     "presence advert",
}
MUST_NOT = {
    "pair_wire.inc.c": "pairing's frames are ctl_xch jobs — the menu path keyed bare from settings_drain",
    "mode_dmr.inc.c":  "the RX service must never key the data-call TX chain (2 KB stack, no standoff)",
    "ping_wire.inc.c": "the PING and PONG are ctl_xch jobs",
    "timesync_wire.inc.c": "the TIMEREQ and TIMERESP are ctl_xch jobs",
    "call_wire.inc.c": "CALL/CALL_ACK/CALL_END are an XCH_CALL job — it keyed from the no-bus idle deliver and "
                       "from t_service (2 KB stack, the ring-timeout CALL_END)",
}


def strip(src):
    """Remove /*...*/, //... and string literals so only CODE is matched."""
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//[^\n]*", " ", src)
    src = re.sub(r'"(?:\\.|[^"\\])*"', '""', src)
    return src


def units(root):
    return sorted(f for f in fwsrc.names(root) if f.endswith(".inc.c") or f == "main.c")


def check(root=None):
    root = root or MON
    fails, checks = [], 0
    keyers = {}
    for fn in units(root):
        src = strip(open(fwsrc.path(fn, root), encoding="utf-8").read())
        hits = [m.group(1) for m in SEND.finditer(src)]
        # a DEFINITION of an entry point is not a call to it
        hits = [h for h in hits if not re.search(r"static\s+int\s+%s\s*\(" % h, src)] if fn == "ctl_burst_tx.inc.c" else hits
        if hits:
            keyers[fn] = hits
    checks += 1
    for fn in sorted(keyers):
        if fn in MUST_NOT:
            fails.append("%s keys a control burst (%s) — %s" % (fn, ", ".join(sorted(set(keyers[fn]))), MUST_NOT[fn]))
        elif fn not in ALLOWED:
            fails.append("%s keys a control burst directly (%s) — request a ctl_xch job instead, or add it to "
                         "ALLOWED with the reason" % (fn, ", ".join(sorted(set(keyers[fn])))))
    checks += 1
    for fn in ALLOWED:
        if not os.path.exists(fwsrc.path(fn, root)):
            fails.append("ALLOWED names %s, which no longer exists — shrink the list" % fn)

    # 3. the engine's send is inside the bracket
    checks += 1
    x = strip(open(fwsrc.path("ctl_xch.inc.c", root), encoding="utf-8").read())
    m = re.search(r"static\s+void\s+xch_service\s*\(\s*void\s*\)\s*\{(.*?)\n\}", x, re.S)
    if not m:
        fails.append("ctl_xch.inc.c: xch_service() not found")
    else:
        body = m.group(1)
        b = re.search(r"\bctlb_key_begin\s*\(", body)
        s = SEND.search(body)
        e = re.search(r"\bctlb_key_end\s*\(", body[s.end():]) if s else None
        if not (b and s and e and b.start() < s.start()):
            fails.append("ctl_xch.inc.c: xch_service() must key BETWEEN ctlb_key_begin() and ctlb_key_end() "
                         "(the bus + the PTT/received-call standoff)")

    # 4. the engine is run
    checks += 1
    ms = strip(open(fwsrc.path("main.c", root), encoding="utf-8").read())
    if not re.search(r"\bxch_service\s*\(\s*\)\s*;", ms):
        fails.append("main.c never calls xch_service() — every ctl_xch job would sit queued forever")

    # 5. the delivery runs on the console thread: exactly the idle tick and dmr_listen
    checks += 1
    DELIVER_OK = {("main.c", "wait_key"), ("mode_dmr.inc.c", "dmr_listen")}   # wait_key = the idle tick
    seen = set()
    for fn in units(root):
        src = strip(open(fwsrc.path(fn, root), encoding="utf-8").read())
        for m in re.finditer(r"\bctlm_deliver\s*\(\s*\)", src):
            if re.match(r"\s*;", src[m.end():]) and re.search(r"static\s+int\s*$", src[:m.start()]):
                continue                                   # the forward declaration
            if re.match(r"\s*\{", src[m.end():]):
                continue                                   # the definition
            fns = re.findall(r"^[A-Za-z_][\w \*]*?\b(\w+)\s*\([^;{}]*\)\s*\{", src[:m.start()], re.M)   # column-0 definitions
            owner = fns[-1] if fns else "?"
            seen.add((fn, owner))
            if (fn, owner) not in DELIVER_OK:
                fails.append("%s: %s() calls ctlm_deliver() — the delivery belongs to the CONSOLE thread only (the idle "
                             "tick, dmr_listen); on t_service it runs SPAKE2 + flash writes racing pair_service"
                             % (fn, owner))
    for want in DELIVER_OK:
        if want not in seen:
            fails.append("%s: %s() no longer delivers control messages — a data listen (or the idle tick) would "
                         "authenticate nothing" % want)

    # 6. in both loops the DELIVERY runs BEFORE the keyer: with xch_service first, a pass after a stall would air the
    # next try (new nonce) or give up before the parked reply was read, and the good reply would be refused.
    checks += 1
    for fn in ("main.c", "mode_dmr.inc.c"):
        src = strip(open(fwsrc.path(fn, root), encoding="utf-8").read())
        d = [m.start() for m in re.finditer(r"\bctlm_deliver\s*\(\s*\)\s*;", src)]
        for d0 in d:
            # the ARQ too: ahead of the pump, a last try would expire with its ACK already parked
            for keyer in ("xch_service();", "ctlb_arq_service();"):
                back = src.rfind(keyer, 0, d0)
                # the keyer that shares this delivery's loop must come AFTER it — none within a loop body ahead of it (a
                # second call after it does not excuse one before: the one before is the one that overtakes the reply)
                if back >= 0 and d0 - back < 3000:
                    fails.append("%s: %s runs BEFORE ctlm_deliver() in the same loop — a parked reply is overtaken "
                                 "by a retry / give-up" % (fn, keyer[:-3]))
    # 7. the BAND-PLAN keyers (advert / push: group, individual, or of a given plan) are called only by bpw_service and
    # the Send to Net it calls (bpw_net_send; both bracketed by bpw_key_begin — check_bandplan_wire pins that), the
    # console's cmd_plan (under dispatch's bus) and their own wrappers. A page that keyed a push from settings_drain() —
    # no bus, no bracket, and rule 1 blind to it because bpw_push_* is not a ctlb_* name — took the master's SCT down
    # mid-push (6 E-0102 + 2 E-0202 within ~1 s). The `_of` forms (a given plan: #111's draft) are keyers too (R-C5).
    checks += 1
    BPW = re.compile(r"\b(bpw_push(?:_to|_of)?|bpw_advert(?:_to|_of)?)\s*\(")
    BPW_OK = {("bandplan_wire.inc.c", "bpw_service"), ("bandplan_wire.inc.c", "bpw_net_send"),
              ("bandplan_store.inc.c", "cmd_plan"),
              ("bandplan_wire.inc.c", "bpw_advert"),                                       # the group advert wrapper
              ("bandplan_wire.inc.c", "bpw_advert_to"), ("bandplan_wire.inc.c", "bpw_push_to")}   # the live-plan wrappers
    for fn in units(root):
        src = strip(open(fwsrc.path(fn, root), encoding="utf-8").read())
        for m in BPW.finditer(src):
            if re.search(r"static\s+int\s+$", src[:m.start()]):
                continue                                   # a definition or forward declaration
            fns = re.findall(r"^[A-Za-z_][\w \*]*?\b(\w+)\s*\([^;{}]*\)\s*\{", src[:m.start()], re.M)
            owner = fns[-1] if fns else "?"
            if (fn, owner) not in BPW_OK:
                fails.append("%s: %s() calls %s() — a plan transmission keys only from bpw_service (in the bracket) or the "
                             "console's `plan` (under the bus); request it (bpw_net_request) instead" % (fn, owner, m.group(1)))
    return fails, checks


def selftest():
    import shutil, tempfile
    d = tempfile.mkdtemp(prefix="ctlkeyers")
    bad = 0
    try:
        for f in fwsrc.names():
            if f.endswith((".c", ".h")):
                shutil.copy(fwsrc.path(f), d)
        # the idle tick's deliver line, taken from the source with whatever its comment says: a case anchors on code, never
        # on a comment's wording (a reworded comment broke this one, #179)
        _m = re.search(r"            if \(ctlb_service\(\)\) \(void\)ctlm_deliver\(\);[^\n]*\n"
                       r"            g_con_sec = CON_SEC_XCH;\n            xch_service\(\);",
                       open(os.path.join(d, "main.c"), encoding="utf-8").read())
        idle_deliver = _m.group(0) if _m else "<the idle tick's deliver line was not found in main.c>"
        cases = [
            ("pairing keys an offer itself again (the menu-path defect)",
             "pair_wire.inc.c", "static void pair_cmd_reoffer(void)\n{",
             "static void pair_cmd_reoffer(void)\n{ (void)ctlb_tx_message_at(g_pq->pake.T, 32u, 0, 0, 1, 0);"),
            ("the RX service keys a reply again",
             "mode_dmr.inc.c", "static void dmr_drv_rx_leave(void);   /* fwd: defined below DMR_DRIVER */",
             "static void dmr_drv_rx_leave(void);   /* fwd: defined below DMR_DRIVER */\n"
             "static void svc_reply(void){ (void)ctlb_tx_message(0, 0u, 0u, 0u, 1); }"),
            ("a new unit keys directly",
             "about.inc.c", "#define MON_UNIT_ABOUT 1",
             "#define MON_UNIT_ABOUT 1\nstatic void stray(void){ (void)ctlb_send_arq(0, 0u, 1u); }"),
            ("the engine keys outside the bracket",
             "ctl_xch.inc.c", "if (!ctlb_key_begin()) { st->deferred++; return; }", "/*x*/"),
            ("the call path keys its own message again",
             "call_wire.inc.c", "    xch_request(XCH_CALL, &s);",
             "    (void)ctlb_tx_message(0, 0u, s.dst, g_dmr_id, (int)s.group);"),
            ("the Hop Plan page keys the plan push itself again",
             "plan_menu.inc.c", "#define PLAN_MENU_NET_SEND() bpw_net_request()", "#define PLAN_MENU_NET_SEND() bpw_push_to(0u)"),
            ("a menu action keys a given plan's push (the _of form, #111's draft)",
             "settings_apply.inc.c", "static void settings_drain(void)\n{",
             "static void settings_drain(void)\n{ (void)bpw_push_of(0u, &g_bp, bp_version());"),
            ("a menu action keys a plan advert",
             "settings_apply.inc.c", "static void settings_drain(void)\n{", "static void settings_drain(void)\n{ (void)bpw_advert();"),
            ("nobody runs the engine",
             "main.c", "xch_service();", "/*x*/"),
            ("the RX service tick delivers again",
             "mode_dmr.inc.c", "        uint16_t pl = g_cd_paylen;",
             "        if(g_dmr_rx_dataonly && ctlb_service()) (void)ctlm_deliver();\n        uint16_t pl = g_cd_paylen;"),
            ("the data listen delivers nothing",
             "mode_dmr.inc.c", "        if(ctlb_service()) (void)ctlm_deliver();\n", ""),
            ("the data listen keys before it delivers",
             "mode_dmr.inc.c", "        if(ctlb_service()) (void)ctlm_deliver();\n",
             "        xch_service();\n        if(ctlb_service()) (void)ctlm_deliver();\n"),
            ("the data listen runs the ARQ before it delivers",
             "mode_dmr.inc.c", "        if(ctlb_service()) (void)ctlm_deliver();\n",
             "        ctlb_arq_service();\n        if(ctlb_service()) (void)ctlm_deliver();\n"),
            ("the idle tick keys before it delivers",
             "main.c", idle_deliver,
             "            g_con_sec = CON_SEC_XCH;\n            xch_service();\n            if (ctlb_service()) (void)ctlm_deliver();"),
        ]
        for name, fn, a, b in cases:
            p = os.path.join(d, fn)
            orig = open(p, encoding="utf-8").read()
            if a not in orig:
                print("  %-58s -> SELFTEST BROKEN: anchor absent in %s" % (name, fn)); bad += 1; continue
            open(p, "w").write(orig.replace(a, b, 1))
            hit = check(d)[0]
            print("  %-58s -> %s" % (name, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
            open(p, "w").write(orig)
        clean = check(d)[0]
        print("  %-58s -> %s" % ("unmutated copy", "clean" if not clean else "*** FALSE POSITIVE ***: %s" % clean))
        if clean:
            bad += 1
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    fails, checks = check()
    for f in fails:
        print("FAIL: " + f)
    if fails:
        print("ctlkeyerscheck: %d FAILED of %d" % (len(fails), checks))
        sys.exit(1)
    print("ctlkeyerscheck: %d checks passed (%d units may key a control burst)" % (checks, len(ALLOWED)))

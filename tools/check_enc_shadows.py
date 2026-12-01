"""check_enc_shadows — AES voice encryption has TWO shadows; writing one and not the other transmits in the clear.

`g_enc_on` is the live flag. The walkie / front-panel PTT path reads `g_pttp_enc` (mode_dmr.inc.c). A code path that
sets only `g_enc_on` leaves the screen saying ENCRYPTED while a PTT press goes out IN THE CLEAR — a security defect that
is invisible by reading and one forgotten line away at all times.

check_menu_setters.py enforces this only for the menu's apply case; writers outside the menu (the console, the call
layer, the listen) need this gate.

WHAT IT DOES: every `g_enc_on =` assignment must have a `g_pttp_enc =` assignment WITHIN 5 LINES, unless its function
is in ALLOW below with a reason. Allowlisted entries are NOT approvals — they are recorded open defects.

ADJACENCY, NOT MERE PRESENCE. "Does the function assign g_pttp_enc anywhere?" is not enough: call_do() sets both when
ARMING a call and restores both when the call ENDS, so deleting the arm-path g_pttp_enc would still leave the
restore-path one and pass the very defect this gate exists to catch. The invariant is that the two move TOGETHER at
each site, so that is what is checked.

Every operator write goes through enc_set_operator; ALLOW is empty, and DIRECT_WRITERS names the only owners. 0xFF in
g_pttp_enc means "keep", never ON: the walkie reads `g_pttp_enc == 0xFFu ? g_enc_on : g_pttp_enc`, and the "keep" rule
below rejects every other truth test of it.

Order-only prerequisite of `make` (target: encshadowcheck).
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# (file, function) -> why it is not (yet) fixed. Recorded open defects, not blessings.
ALLOW = {
    # EMPTY: the `ptt` arm-copy and `hw enc` go through enc_set_operator, which writes both shadows (or hands the choice
    # to a call that owns them). An entry here is a recorded open defect.
}
# the ONLY functions that may write g_enc_on directly: the one operator setter, the call's own save/restore
# (VOICE_START/STOP), the boot load, and the `dmr2 rx` listen's own nested save/restore (the nesting rules below).
DIRECT_WRITERS = {("call_wire.inc.c", "enc_set_operator"), ("call_wire.inc.c", "call_do"), ("call_wire.inc.c", "call_voice_release"),
                  ("radio_cfg.inc.c", "radio_cfg_load"), ("mode_dmr.inc.c", "cmd_dmr2"),
                  ("main.c", "mon_fault_land_owners")}   # the fault landing ends a listen's hold, as the listen does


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


def functions(src):
    """(name, body) for every top-level function — brace matching, not regex-per-line."""
    out = []
    for m in re.finditer(r'\n[a-zA-Z_][\w \t\*]*?([a-zA-Z_]\w*)\s*\([^;{)]*\)\s*\{', src):
        i = src.index("{", m.end() - 1); d = 0
        for j in range(i, len(src)):
            if src[j] == "{": d += 1
            elif src[j] == "}":
                d -= 1
                if d == 0:
                    out.append((m.group(1), src[i:j + 1])); break
    return out


# a WRITE in any spelling: `=`, `^=` / `|=` / `++` / an escaping pointer (`&g_enc_on`)
def _wr(g):
    # ...and the shift-assigns `<<=` / `>>=`
    return (r"\b%s\s*(?:(?:<<|>>|[|&^+\-*/%%])?=(?!=)|\+\+|--)|(?:\+\+|--)\s*%s\b|&\s*%s\b(?!\s*[&=])" % (g, g, g))
WR_LIVE, WR_PTTP = _wr("g_enc_on"), _wr("g_pttp_enc")


def main():
    errs, checked, allowed = [], 0, 0
    files = [f for f in fwsrc.names() if f.endswith(".inc.c")] + ["main.c"]
    seen_writer = False
    for fn in files:
        p = fwsrc.path(fn)
        if not os.path.exists(p):
            continue
        src = strip_comments(open(p, errors="ignore").read())
        if not re.search(WR_LIVE, src):
            continue
        for name, body in functions(src):
            if not re.search(WR_LIVE, body):
                continue
            seen_writer = True
            checked += 1
            if (fn, name) not in DIRECT_WRITERS:
                errs.append("%s:%s() writes g_enc_on directly — the operator's encryption goes through enc_set_operator() "
                            "(call_wire.inc.c), or a private call that owns the pair undoes it at VOICE_STOP"
                            % (fn, name))
            lines = body.split("\n")
            live = [i for i, l in enumerate(lines) if re.search(WR_LIVE, l)]
            pttp = [i for i, l in enumerate(lines) if re.search(WR_PTTP, l)]
            orphan = [i for i in live if not any(abs(i - j) <= 5 for j in pttp)]
            if not orphan:
                continue
            if (fn, name) in ALLOW:
                allowed += 1
                continue
            errs.append("%s:%s() assigns g_enc_on but NOT g_pttp_enc. The walkie PTT path reads "
                        "g_pttp_enc, so this makes the screen say ENCRYPTED while a PTT press "
                        "transmits IN THE CLEAR. Set both, or add it to ALLOW with a reason."
                        % (fn, name))

    # the two save/restore owners NEST: `dmr2 rx` asks whether a call owns the pair before it sets it, and hands its
    # saved value to a call that took it mid-listen instead of writing over the call's AES.
    md = strip_comments(open(fwsrc.path("mode_dmr.inc.c"), errors="ignore").read())
    if "const int call_owned0 = call_enc_owned();" not in md or "call_enc_adopt_saved(enc_save, pttp_save);" not in md:
        errs.append("mode_dmr.inc.c: `dmr2 rx` saves/restores g_enc_on/g_pttp_enc without nesting with a private call's "
                    "VOICE_START/STOP (call_enc_owned / call_enc_adopt_saved) — a call inside the listen ends CLEAR or "
                    "stays encrypted after both finish")
    # ...and the SET side of that nest: the listen writes the pair only when no call owns it
    if not re.search(r"if\(!call_owned0\)\{ g_listen_enc_save = enc_save; g_listen_pttp_save = pttp_save; g_listen_enc_held = 1u;"
                     r"[^\n]*\n\s*g_enc_on = enc; g_pttp_enc = enc; \}", md):
        errs.append("mode_dmr.inc.c: `dmr2 rx` writes g_enc_on/g_pttp_enc over a call that owns them")
    # a listen started INSIDE a call nests inside it: it takes the call's save (the operator's value) as its own and
    # hands the call its token, so the call's VOICE_STOP restores the listen's setting, not the operator's
    if not re.search(r"else \{\s*call_enc_saved\(&g_listen_enc_save, &g_listen_pttp_save\); g_listen_enc_held = 1u;\s*"
                     r"(?:#ifndef LISTEN_FAULT_TOKEN_DROPPED_IN_CALL[^\n]*\n\s*)?call_enc_adopt_saved\(enc, enc\);", md):
        errs.append("mode_dmr.inc.c: a `dmr2 rx` listen started inside a call drops its plain/enc token — when the call ends the "
                    "listen runs (and keys) on the operator's value")
    # every hand-back between the encryption owners is a test-then-write on the held flags, from the console, the menu
    # and the call FSM's threads: each runs under g_call_mx (VOICE_START/STOP hold it inside call_do)
    lk = r"k_mutex_lock\(&g_call_mx\);[^\n]*\n"
    d93 = [("call_wire.inc.c enc_set_operator", strip_comments(open(fwsrc.path("call_wire.inc.c"), errors="ignore").read()),
            lk + r"\s*if \(g_listen_enc_held\) \{ g_listen_enc_save = enc;(?:(?!k_mutex_unlock|\n\}).)*?k_mutex_unlock\(&g_call_mx\);\s*\}"),
           ("mode_dmr.inc.c listen start", md,
            lk + r"\s*const int call_owned0 = call_enc_owned\(\);(?:(?!k_mutex_unlock|puts_).)*?k_mutex_unlock\(&g_call_mx\);"),
           ("mode_dmr.inc.c listen end", md,
            lk + r"\s*if\(g_listen_enc_held\)\{(?:(?!k_mutex_unlock).)*?g_listen_enc_held = 0u;(?:(?!k_mutex_unlock|puts_).)*?k_mutex_unlock\(&g_call_mx\);"),
           ("main.c fault landing", strip_comments(open(fwsrc.path("main.c"), errors="ignore").read()),
            lk + r"\s*if \(g_listen_enc_held\) \{(?:(?!k_mutex_unlock).)*?k_mutex_unlock\(&g_call_mx\);")]
    for where, txt, pat in d93:
        if not re.search(pat, txt, re.S):
            errs.append("%s: the encryption owner hand-back is not inside g_call_mx — a call's VOICE_START/STOP landing between "
                        "the held-flag test and the write strands the call's AES or the operator's value" % where)
    # a walkie started while a call / listen owns the pair defaults to the operator's choice (read under g_call_mx),
    # never the owner's forced value
    if not re.search(r"if\(encq < 0 && walkie\)\{ k_mutex_lock\(&g_call_mx\); if\(call_enc_owned\(\) \|\| g_listen_enc_held\) op_enc = enc_operator\(\); "
                     r"k_mutex_unlock\(&g_call_mx\); \}", md) or "(walkie && op_enc != 0xFFu) ? op_enc" not in md:
        errs.append("mode_dmr.inc.c: a walkie started inside a call defaults to the call's forced AES — it stays on after the call "
                    "(VOICE_STOP restores the listen's token) against the operator's Encrypt = off")
    # a data over clears the voice privacy LC its terminator would otherwise carry
    dk = re.search(r"static void dmr_data_key\(const engine_ctx \*c\)\{(.*?)\n\}", md, re.S)
    if not dk or not re.search(r"(?:#ifndef DATA_FAULT_STALE_LC_PRIV[^\n]*\n\s*)?g_dmr_lc_priv = 0u;", dk.group(1)):
        errs.append("mode_dmr.inc.c: dmr_data_key leaves g_dmr_lc_priv from the last voice over — the data over's terminator "
                    "claims an encrypted voice call (FID 0x10 / SVC 0x40)")
    # the listen's arm and its walkie overs take the LIVE flag, not the console token
    if not re.search(r"c\.enc = \(uint8_t\)\(g_enc_on \? 1u : 0u\);", md) \
            or not re.search(r"engine_ctx tx = c;\s*tx\.enc = \(uint8_t\)\(g_enc_on \? 1u : 0u\);", md):
        errs.append("mode_dmr.inc.c: `dmr2 rx` arms / keys its walkie overs from the console token instead of g_enc_on — "
                    "`plain` inside a call that owns AES keys in the clear")
    # THE ONE OVER refuses a PLAIN key while a call owns AES — `dmr2 tx plain` / walkone build their own context, so the
    #   refusal lives in dmr_over (every caller), before the PA
    ov = re.search(r"static void dmr_over\(engine_ctx \*c, const over_policy \*p\)\{(.*?)ctl_add\('K', 0\);", md, re.S)
    if not ov or not re.search(r"if\(!c->enc && call_enc_owned\(\)\)\{[^}]*\breturn;", ov.group(1)):
        errs.append("mode_dmr.inc.c: dmr_over() keys a PLAIN over while a private call owns encryption (`dmr2 tx plain`, "
                    "walkone) — clear voice inside an encrypted call")
    # encryption is DMR-only: no clear FM key while a call owns AES (the ONE FM key-down, fm_over_impl, reached by the
    #   button AND `hw atx`), and the status bar never says ENCRYPTED on an analog channel
    fm = strip_comments(open(fwsrc.path("mode_fm.inc.c"), errors="ignore").read())
    fo = re.search(r"static int fm_over_impl\([^)]*\)\{(.*?)audio_quiet_begin\(\);", fm, re.S)
    if not fo or not re.search(r"if\(call_enc_owned\(\)\)\{[^}]*\breturn 0;\s*\}", fo.group(1)):
        errs.append("mode_fm.inc.c: fm_over_impl() keys clear FM while a private call owns encryption")
    ut = strip_comments(open(fwsrc.path("ui_tick.inc.c"), errors="ignore").read())
    # ...and during a voice over it shows what THAT over airs (the latch set at the key, cleared at the un-key)
    if not re.search(r"st\.enc\s*=\s*\(uint8_t\)\(g_mode == MODE_DMR && \(g_tx_voice_enc != 0xFFu \? g_tx_voice_enc : g_enc_on\)\);", ut) \
            or not re.search(r"g_dmr_lc_priv = c->enc \? 1u : 0u;[^\n]*\n\s*g_tx_voice_enc = g_dmr_lc_priv;", md) \
            or not re.search(r"static void dmr_drv_tx_unkey\(const engine_ctx \*c\)\{\s*g_tx_voice_enc = 0xFFu;", md):
        errs.append("ui_tick.inc.c / mode_dmr.inc.c: the status bar shows the setting, not what the voice over airs — `dmr2 tx plain` "
                    "with Encrypt on reads SECURE while airing clear")
    if not re.search(r"st\.enc\s*=\s*\(uint8_t\)\(g_mode == MODE_DMR && ", ut):
        errs.append("ui_tick.inc.c: the status bar shows ENCRYPTED on an analog channel (st.enc not gated on MODE_DMR)")
    # the same truth for HOP: FM never hops, so the screens read fh_shown() (configured AND in DMR), never fh_enabled()
    #   — otherwise an FM channel shows "Hopping UHF 5/6" + HOP and loses its repeater-split line to it
    md_sh = re.search(r"static int\s+fh_shown\(void\)\s*\{([^}]*)\}", md)
    if not md_sh or not re.search(r"\bg_mode\s*==\s*MODE_DMR\s*&&\s*fh_enabled\s*\(\s*\)", md_sh.group(1)):
        errs.append("mode_dmr.inc.c: fh_shown() is not `g_mode == MODE_DMR && fh_enabled()` — an FM channel would show HOP")
    if not re.search(r"st\.hop_on\s*=\s*\(uint8_t\)\(fh_shown\(\)\s*\?", ut):
        errs.append("ui_tick.inc.c: st.hop_on does not read fh_shown() — the main screen and status bar show HOP on an analog channel")
    # the periodic call service re-inits a cleared FSM at once (call_wire_init releases a held AES)
    cw = strip_comments(open(fwsrc.path("call_wire.inc.c"), errors="ignore").read())
    cs = re.search(r"static void call_service\(void\)\s*\{(.*?)\n\}", cw, re.S)
    if not cs or not re.search(r"if \(!g_call_ready\) \{ call_wire_init\(\); return; \}", cs.group(1)) \
            or not re.search(r"static void call_wire_init\(void\)\s*\{\s*if \(g_call_ready\) return;(?:(?!\breturn\b).|\{ k_mutex_unlock\(&g_call_mx\); return; \})*?"
                              r"call_voice_release\(\);\s*CALL_TOUCH\(call_fsm_init", cw, re.S):
        errs.append("call_wire.inc.c: a cleared g_call_ready (role write / `call me`) is not re-inited by call_service — a call's "
                    "forced AES stays on with no call")
    # a menu change while a call owns the pair becomes what the call restores, not a value VOICE_STOP reverts
    sa = strip_comments(open(fwsrc.path("settings_apply.inc.c"), errors="ignore").read())
    if not re.search(r"case SET_ENCRYPT:\s*enc_set_operator\(", sa):
        errs.append("settings_apply.inc.c: SET_ENCRYPT bypasses enc_set_operator — a change while a call owns the pair is "
                    "reverted at VOICE_STOP")
    cw = strip_comments(open(fwsrc.path("call_wire.inc.c"), errors="ignore").read())
    so = re.search(r"static void enc_set_operator\(uint8_t enc\)\s*\{(.*?)\n\}", cw, re.S)
    # the OUTER owner first: a listen holds the pair only when no call did (call_owned0), so when both hold, the listen
    # is outer — the listen arm, ELSE the call arm, ELSE the live pair
    if not so or not re.search(r"if \(g_listen_enc_held\) \{ g_listen_enc_save = enc; g_listen_pttp_save = enc; \}\s*"
                               r"else if \(call_enc_owned\(\)\) call_enc_adopt_saved\(enc, enc\);\s*"
                               r"else \{ g_enc_on = enc; g_pttp_enc = enc; \}", so.group(1)):
        errs.append("call_wire.inc.c: enc_set_operator() does not nest listen-outside-call — a change "
                    "written into the call's save is put under a listen that is still running")
    # the `dmr2 rx` listen is the THIRD owner: while it holds the pair, an operator change goes to what the listen
    # restores, and enc_operator() (menu, Save) reads that — not the listen's console token.
    if not so or not re.search(r"if \(g_listen_enc_held\) \{ g_listen_enc_save = enc; g_listen_pttp_save = enc; \}", so.group(1)):
        errs.append("call_wire.inc.c: enc_set_operator() writes through a `dmr2 rx` listen that holds the pair — the listen's "
                    "restore then undoes the operator's change")
    # the listen's crypto-mismatch re-arms (both) never restart the SCT under a call being received — the service's
    # per-arm reset would not run for it. Both sites read dmr_rx_arm_stale() — the ONE "arm != settings" test
    # (encryption OR Clear RX, arm_table.inc.c); its definition is pinned below so the encryption term cannot quietly
    # leave it
    m4 = re.findall(r"dmr_rx_arm_stale\([^\n]*\bdmr_drv_rearm\b|if\(prior_dmr && dmr_rx_arm_stale\([^\n]*", md)
    at = strip_comments(open(fwsrc.path("arm_table.inc.c"), errors="ignore").read())
    # ...and the colour code: pairing's take-over (Cc 1) and the menu's Cc move g_dmr_cc without an arm
    if not re.search(r"static int dmr_rx_arm_stale\(uint8_t enc\)\{ return g_arm_ctx\.enc != enc \|\| "
                     r"g_rx_arm_relay != dmr_rx_relay_wanted\(enc\) \|\| g_arm_ctx\.cc != \(uint8_t\)\(g_dmr_cc & 0x0fu\); \}", at):
        errs.append("arm_table.inc.c: dmr_rx_arm_stale() is not `g_arm_ctx.enc != enc || g_rx_arm_relay != "
                    "dmr_rx_relay_wanted(enc) || g_arm_ctx.cc != (uint8_t)(g_dmr_cc & 0x0fu)` — a re-arm site would miss an "
                    "encryption, a Clear RX or a colour-code change")
    # ... guarded by radio_rx_busy(): delivery recency OR a recent carrier OR a promoted RX FSM
    busy = re.search(r"static int radio_rx_busy\(void\)\{ return radio_rx_call_active\(\) \|\| radio_carrier_recent\(\) "
                     r"\|\| g_dmr_rxtrans != 0u; \}", md)
    if len(m4) != 2 or not all("!radio_rx_busy()" in x for x in m4) or not busy:
        errs.append("mode_dmr.inc.c: a `dmr2 rx` crypto-mismatch re-arm can restart the SCT under a call being received "
                    "(%d site(s) found, want 2, each guarded by !radio_rx_busy() = delivery || carrier || rxtrans) "
                    "" % len(m4))
    # `ptt arm` re-applies the profile's g_pttp_enc — but while a call/listen owns the pair it holds the OWNER's value
    # (a call's forced AES), so the arm must not feed it to the operator setter then
    mc = strip_comments(open(fwsrc.path("main.c"), errors="ignore").read())
    if not re.search(r"if\(g_pttp_enc!=0xFFu && \(call_enc_owned\(\) \|\| g_listen_enc_held\)\)[^\n]*\n\s*else if\(g_pttp_enc!=0xFFu\)\{ "
                     r"enc_set_operator\(g_pttp_enc\);", mc):
        errs.append("main.c: `ptt arm` feeds g_pttp_enc to enc_set_operator while a call/listen owns the pair — the call's "
                    "forced AES becomes the operator's setting after the call")
    eo = re.search(r"static uint8_t enc_operator\(void\)\s*\{(.*?)\n\}", cw, re.S)
    if not eo or not re.search(r"if \(g_listen_enc_held\) return g_listen_enc_save;\s*if \(call_enc_owned\(\)\) return "
                               r"g_call_enc_save;\s*return g_enc_on;", eo.group(1)):
        errs.append("call_wire.inc.c: enc_operator() reports a `dmr2 rx` listen's token as the operator's choice — the menu shows "
                    "it and Save persists it")
    if not re.search(r"if\(g_listen_enc_held\)\{[^\n]*\n\s*enc_save = g_listen_enc_save; pttp_save = g_listen_pttp_save;[^\n]*\n\s*g_listen_enc_held = 0u;", md):
        errs.append("mode_dmr.inc.c: `dmr2 rx` restores its own copy, not the operator's (possibly changed) choice, and/or never "
                    "releases the hold")
    # g_pttp_enc == 0xFF means "keep" (main.c init, `ptt arm`): no truth test of it may read 0xFF as ON
    for fn2 in [f for f in fwsrc.names() if f.endswith(".inc.c")] + ["main.c"]:
        t2 = strip_comments(open(fwsrc.path(fn2), errors="ignore").read())
        # EVERY READ, classified — not a list of bad shapes: a truth-test list misses `!= 0u`, `> 0`, `& 1u`, a
        #   pass-through (`e = g_pttp_enc`, `enc_set_operator(g_pttp_enc)`), and an exemption for any `0xFFu` comparison
        #   earlier on the line accepts either polarity (`g_pttp_enc != 0xFFu || g_pttp_enc`). A read is allowed in
        #   exactly four shapes:
        #     1. the comparison with "keep" itself:              g_pttp_enc == 0xFFu / != 0xFFu
        #     2. a copy into a save slot (restored verbatim):     <..save..> = g_pttp_enc;
        #     3. inside an `if(g_pttp_enc != 0xFFu){ ... }` block (the 0xFF case is excluded)
        #     4. the ELSE arm of `g_pttp_enc == 0xFFu ? <keep> : ( ... g_pttp_enc ... )`
        for m in re.finditer(r"\bg_pttp_enc\b", t2):
            a0, a1 = m.start(), m.end()
            if re.match(r"\s*(?:(?:<<|>>|[|&^+\-*/%])?=(?!=)|\+\+|--)", t2[a1:a1 + 6]):
                continue                                                     # a write (judged by the writer rules)
            ls = t2.rfind("\n", 0, a0) + 1; line_pre = t2[ls:a0]
            if re.match(r"\s*static\b", t2[ls:t2.find("\n", a1)]) and re.search(r"\bg_pttp_enc\s*=", t2[ls:t2.find("\n", a1)]):
                continue                                                     # the declaration / initialiser
            if re.match(r"\s*[!=]=\s*0xFFu\b", t2[a1:a1 + 12]):
                continue                                                     # 1
            if re.search(r"\b\w*save\w*\s*=\s*$", line_pre) and re.match(r"\s*;", t2[a1:a1 + 4]):
                continue                                                     # 2
            guard = None
            for gm in re.finditer(r"\bif\s*\(\s*g_pttp_enc\s*!=\s*0xFFu\s*\)\s*\{", t2[:a0]):
                guard = gm
            if guard is not None:
                bs = guard.end() - 1; d = 0; be = len(t2)
                for k in range(bs, len(t2)):
                    if t2[k] == "{": d += 1
                    elif t2[k] == "}":
                        d -= 1
                        if d == 0: be = k; break
                if bs < a0 < be:
                    continue                                                 # 3
            tg = list(re.finditer(r"\bg_pttp_enc\s*==\s*0xFFu\s*\?", line_pre))
            if tg and ":" in line_pre[tg[-1].end():]:
                continue                                                     # 4
            errs.append("%s:%d a read of g_pttp_enc outside the four allowed shapes (`%s`) — 0xFF means \"keep\", and this "
                        "reads it as a value / as ENCRYPTED"
                        % (fn2, t2.count("\n", 0, a0) + 1, " ".join(t2[max(ls, a0 - 30):a1 + 15].split())))
    # what is SAVED / SHOWN is the operator's choice, not the call's forced AES
    st = strip_comments(open(fwsrc.path("settings_store.inc.c"), errors="ignore").read())
    rc = strip_comments(open(fwsrc.path("radio_cfg.inc.c"), errors="ignore").read())
    if not re.search(r"case SET_ENCRYPT:\s*\*out = enc_operator\(\)", st) or "c->enc  = enc_operator()" not in rc:
        errs.append("settings_store / radio_cfg persist g_enc_on, not enc_operator() — a Save between a private call's "
                    "overs stores the call's forced AES")
    if not seen_writer:
        print("check_enc_shadows FAILED: found ZERO writers of g_enc_on — the parser is broken, so "
              "this gate would pass anything. Fix it, do not ignore this.")
        return 1
    if errs:
        print("check_enc_shadows FAILED:")
        for e in errs: print("   " + e)
        return 1
    print("check_enc_shadows: PASS — %d function(s) write g_enc_on; %d also write g_pttp_enc, "
          "%d allowlisted (deliberate, reasons in ALLOW); the dmr2 rx / call owners nest" % (checked, checked - allowed, allowed))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the one-shadow write, both ways."""
    import gateproof
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    md, cw, mc = fw("mode_dmr.inc.c"), fw("call_wire.inc.c"), fw("main.c")
    return gateproof.prove(__file__, [
        ("a writer that sets g_enc_on and NOT g_pttp_enc", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_enc(void){ g_enc_on = 1u; }\n"),
        ("`!= 0u` reads keep as ON", "mode_dmr.inc.c", None,
         "\nstatic int zz_gx6a(void){ return g_pttp_enc != 0u; }\n"),
        ("a bit test", "mode_dmr.inc.c", None,
         "\nstatic int zz_gx6b(void){ return (g_pttp_enc & 1u) ? 1 : 0; }\n"),
        ("a pass-through copy", "mode_dmr.inc.c", None,
         "\nstatic int zz_gx6c(void){ uint8_t e = g_pttp_enc; return e; }\n"),
        ("the wrong-polarity exemption", "mode_dmr.inc.c", None,
         "\nstatic int zz_gx6d(void){ return g_pttp_enc != 0xFFu || g_pttp_enc; }\n"),
        ("a shift-assign writer that skips g_enc_on's twin", "mode_dmr.inc.c", None,
         "\nstatic void zz_gx6e(void){ g_enc_on <<= 1; }\n"),
        ("FM keys inside an AES call", "mode_fm.inc.c",
         "    if(call_enc_owned()){ g_over_refused++; km_lcd(\"AES CALL: DMR ONLY\"); return 0; }\n", ""),
        ("analog shows ENCRYPTED", "ui_tick.inc.c",
         "st.enc  = (uint8_t)(g_mode == MODE_DMR && (g_tx_voice_enc != 0xFFu ? g_tx_voice_enc : g_enc_on));", "st.enc  = (uint8_t)((g_tx_voice_enc != 0xFFu ? g_tx_voice_enc : g_enc_on));"),
        ("the main screen shows HOP on an analog channel", "ui_tick.inc.c",
         "st.hop_on   = (uint8_t)(fh_shown() ? 1u : 0u);", "st.hop_on   = (uint8_t)(fh_enabled() ? 1u : 0u);"),
        ("fh_shown ignores the mode", "mode_dmr.inc.c",
         "static int      fh_shown(void)    { return g_mode == MODE_DMR && fh_enabled(); }", "static int      fh_shown(void)    { return fh_enabled(); }"),
        ("the screen shows the setting during a plain over", "ui_tick.inc.c",
         "st.enc  = (uint8_t)(g_mode == MODE_DMR && (g_tx_voice_enc != 0xFFu ? g_tx_voice_enc : g_enc_on));", "st.enc  = (uint8_t)(g_mode == MODE_DMR && g_enc_on);"),
        ("the latch never cleared at the un-key", "mode_dmr.inc.c",
         md, code_mutant(md, r"g_tx_voice_enc = 0xFFu;", "", scope=r"static void dmr_drv_tx_unkey\s*\(")),
        ("a data terminator carries the voice privacy LC", "mode_dmr.inc.c",
         "#ifndef DATA_FAULT_STALE_LC_PRIV     /* R-C3 */\n    g_dmr_lc_priv = 0u;\n#endif", ""),
        ("the walkie defaults to the owner's forced value", "mode_dmr.inc.c",
         "if(call_enc_owned() || g_listen_enc_held) op_enc = enc_operator();", "if(0) op_enc = enc_operator();"),
        ("the call service waits for a call message to re-init", "call_wire.inc.c",
         "    if (!g_call_ready) { call_wire_init(); return; }", "    if (!g_call_ready) return;"),
        ("a plain over inside an encrypted call", "mode_dmr.inc.c",
         "    if(!c->enc && call_enc_owned()){", "    if(0){"),
        ("dmr2 rx restores over a call that took the pair", "mode_dmr.inc.c",
         "if(call_enc_owned()) call_enc_adopt_saved(enc_save, pttp_save);", "if(0) {}"),
        ("dmr2 rx sets the pair over a call that owns it", "mode_dmr.inc.c",
         "        if(!call_owned0){ g_listen_enc_save", "        { g_listen_enc_save"),
        ("the listen's token dropped inside a call", "mode_dmr.inc.c",
         "            call_enc_adopt_saved(enc, enc);\n#endif", "#endif"),
        ("the listen inside a call holds nothing", "mode_dmr.inc.c",
         "call_enc_saved(&g_listen_enc_save, &g_listen_pttp_save); g_listen_enc_held = 1u;", "(void)0;"),
        ("the setter writes through the listen", "call_wire.inc.c",
         "    if (g_listen_enc_held) { g_listen_enc_save = enc; g_listen_pttp_save = enc; }", ""),
        ("the menu reads the listen's token", "call_wire.inc.c",
         "    if (g_listen_enc_held) return g_listen_enc_save;\n", ""),
        ("the menu checks the inner call before the outer listen", "call_wire.inc.c",
         "    if (g_listen_enc_held) return g_listen_enc_save;\n    if (call_enc_owned()) return g_call_enc_save;",
         "    if (call_enc_owned()) return g_call_enc_save;\n    if (g_listen_enc_held) return g_listen_enc_save;"),
        ("the setter writes the inner call's save under the outer listen", "call_wire.inc.c",
         "    else if (call_enc_owned()) call_enc_adopt_saved(enc, enc);", "    if (call_enc_owned()) call_enc_adopt_saved(enc, enc);"),
        ("the listen restores its own stale copy", "mode_dmr.inc.c",
         "            enc_save = g_listen_enc_save; pttp_save = g_listen_pttp_save;", ""),
        ("the listen arms from the console token", "mode_dmr.inc.c",
         "        c.enc = (uint8_t)(g_enc_on ? 1u : 0u);", "        c.enc = c.enc;"),
        ("a walkie over keys from the console token", "mode_dmr.inc.c",
         "                tx.enc = (uint8_t)(g_enc_on ? 1u : 0u);", ""),
        ("a mid-call menu change is reverted at VOICE_STOP", "settings_apply.inc.c",
         "    case SET_ENCRYPT:   enc_set_operator(", "    case SET_ENCRYPT:   g_pttp_enc = g_enc_on = (uint8_t)("),
        ("`voice enc off` writes the live flag again", "voice_cmds.inc.c",
         "            enc_set_operator(0u);", "            g_enc_on = 0; g_pttp_enc = 0;"),
        ("the setter forgets the call's ownership", "call_wire.inc.c",
         "    else if (call_enc_owned()) call_enc_adopt_saved(enc, enc);\n", ""),
        ("a ^= write of g_enc_on with no g_pttp_enc", "mode_dmr.inc.c", None,
         "\nstatic void zz_g8(void){ g_enc_on ^= 1u; }\n"),
        ("g_enc_on's address escapes to a writer", "mode_dmr.inc.c", None,
         "\nstatic void zz_g8p(void){ uint8_t *p = &g_enc_on; *p = 1u; }\n"),
        ("an if() truth test reads 0xFF as encrypted", "mode_dmr.inc.c", None,
         "\nstatic int zz_g8t(void){ if(g_pttp_enc) return 1; return 0; }\n"),
        ("...a guarded if() truth test", "mode_dmr.inc.c", None,
         "\nstatic int zz_g8ok(void){ return g_pttp_enc != 0xFFu && g_pttp_enc == 1u; }\n", False),
        ("the walkie reads 0xFF as encrypted", "mode_dmr.inc.c",
         "(uint8_t)(g_pttp_enc == 0xFFu ? (g_enc_on ? 1u : 0u) : (g_pttp_enc ? 1u : 0u))", "(uint8_t)(g_pttp_enc ? 1u : 0u)"),
        ("R6S-6 the listen re-arms under a call (entry)", "mode_dmr.inc.c",
         "else if(dmr_rx_arm_stale(c.enc) && !radio_rx_busy()){", "else if(dmr_rx_arm_stale(c.enc)){"),
        ("R6S-6 the listen re-arms under a call (hand-back)", "mode_dmr.inc.c",
         "(uint8_t)(g_enc_on ? 1u : 0u)) && !radio_rx_busy()){", "(uint8_t)(g_enc_on ? 1u : 0u))){"),
        ("the stale test forgets encryption (an enc change never re-arms the listen)", "arm_table.inc.c",
         "return g_arm_ctx.enc != enc || g_rx_arm_relay", "return g_rx_arm_relay"),
        ("the stale test forgets Clear RX (a relay/self-decode change never re-arms)", "arm_table.inc.c",
         "g_rx_arm_relay != dmr_rx_relay_wanted(enc) || ", ""),
        ("the stale test forgets the colour code (pairing's Cc 1 never reaches the receiver)", "arm_table.inc.c",
         " || g_arm_ctx.cc != (uint8_t)(g_dmr_cc & 0x0fu); }", "; }"),
        ("R7S-2 the re-arm guard is blind before the first delivery", "mode_dmr.inc.c",
         "static int radio_rx_busy(void){ return radio_rx_call_active() || radio_carrier_recent() || g_dmr_rxtrans != 0u; }",
         "static int radio_rx_busy(void){ return radio_rx_call_active(); }"),
        ("`ptt arm` adopts a call's forced AES", "main.c",
         "            if(g_pttp_enc!=0xFFu && (call_enc_owned() || g_listen_enc_held)) puts_(\"  enc: kept (a call or listen owns encryption now)\\n\");\n            else if(g_pttp_enc!=0xFFu){",
         "            if(g_pttp_enc!=0xFFu){"),
        ("a Save stores the call's forced AES", "settings_store.inc.c",
         "*out = enc_operator() ? 1u : 0u;", "*out = g_enc_on ? 1u : 0u;"),
        ("the operator setter tests the owners unlocked", "call_wire.inc.c",
         cw, code_mutant(cw, r"k_mutex_lock\(&g_call_mx\);", "", scope=r"static void enc_set_operator\s*\(")),
        ("the listen start hands back unlocked", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>k_mutex_lock\(&g_call_mx\);)\s*const int call_owned0", "")),
        ("the listen end hands back unlocked", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>k_mutex_lock\(&g_call_mx\);)\s*if\(g_listen_enc_held\)\{", "", scope=r"static void cmd_dmr2\s*\(")),
        ("the listen start prints under the call lock", "mode_dmr.inc.c",
         "        k_mutex_unlock(&g_call_mx);\n        if(enc_deferred) puts_(", "        if(enc_deferred) puts_("),
        ("the fault landing hands back unlocked", "main.c",
         mc, code_mutant(mc, r"k_mutex_lock\(&g_call_mx\);", "", scope=r"static void mon_fault_land_owners\s*\(")),
        # POSITIVE CONTROL: the correct two-line form must pass, or every real writer would have to be allowlisted and
        #   the ALLOW table would stop meaning "recorded open defect".
        ("...a new writer that goes through the one setter", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_enc(void){ enc_set_operator(1u); }\n", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

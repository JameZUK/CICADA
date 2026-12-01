"""check_menu_setters — every menu control must have an apply case, and the dual-shadow ones must write BOTH.

Failure modes, each silent on a radio:

 1. A control with NO `case SET_x:` in settings_apply.inc.c. The operator changes it, the screen says
    the new value, and nothing reaches the radio. (settings_apply reports NO DRIVER at runtime, but
    only for ids it knows are unimplemented — a NEW control added to the tree and forgotten here
    would fall to `default` and look identical to a deliberate one.)

 3. A control with an apply but NO READ-BACK and no persistence classification. settings_store.inc.c
    must be able to answer "what is this set to right now?" (settings_read_one, which seeds the menu
    and every save) and "may this be written to flash and replayed at boot?" (settings_persistable).
    A control missing from settings_read_one displays and saves a DEFAULT instead of the real value;
    one missing from settings_persistable silently stops surviving reboots (seven of eleven settings
    once did not survive a power cycle).

 2. A control whose value has TWO shadows, where the apply writes only one. radio_cfg_load()
    mirrors enc and tx power into a PTT PROFILE ("so a front-panel press keys the SAME thing the
    radio came up in"), and mode_dmr.inc.c reads g_pttp_enc on the walkie path. Writing only
    g_enc_on means Digi Encrypt reads "On" on screen while PTT TRANSMITS IN THE CLEAR. That is a
    security defect, it is invisible by reading, and it is one forgotten line away at all times.

Run standalone, or as an order-only prerequisite of `make` (target: menusettercheck).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = fwsrc.MON
# id -> every global that MUST be assigned in its apply case. Sourced from radio_cfg_load(), which is
# the existing code that already knows about both shadows.
DUAL = {"SET_ENCRYPT":  ["g_enc_on", "g_pttp_enc"],
        "SET_TX_POWER": ["g_tx_pl",  "g_pttp_pl"],
        "SET_COLOUR_CODE": ["g_dmr_cc", "g_pttp_cc"]}   # `ptt arm` re-applies g_pttp_cc
# a case may delegate to the ONE setter for its shadows; the setter's body is then what must write both
# (enc_set_operator: the operator's encryption choice, call-owned or not — check_enc_shadows owns its writers).
SETTERS = {"SET_ENCRYPT": ("call_wire.inc.c", "enc_set_operator"),
           # the colour code through pairing's take-over: the operator's value is what comes back
           "SET_COLOUR_CODE": ("pair_wire.inc.c", "pair_cc_set_operator")}

def strip_comments(src):                       # keep line count stable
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

def main():
    menu  = strip_comments(open(fwsrc.path("menu.inc.c")).read())
    apply_= strip_comments(open(fwsrc.path("settings_apply.inc.c")).read())
    # the APPLY switch only: settings_service() also carries `case SET_SQUELCH:` (the deferred live apply), and a case
    #   there is not a menu apply — with the whole file searched, deleting the real one would pass
    _a = apply_.find("static int settings_apply_one(")
    _e = apply_.find("\n}\n", _a)
    if _a < 0 or _e < 0:
        print("check_menu_setters FAILED: settings_apply_one() not found — the apply switch moved")
        return 1
    apply_ = apply_[_a:_e]
    errs, checked = [], 0

    # controls that hold a value must each have an apply case
    ids = set()
    for m in re.finditer(r'\{\s*"[^"]*"\s*,\s*(MI_BOOL|MI_ENUM|MI_U32)\s*,\s*(SET_[A-Z0-9_]+)', menu):
        ids.add(m.group(2))
    # TEXT controls go through a DIFFERENT chokepoint (menu_set_text in settings.inc.c), so a name control could ship
    # with no handler at all unless checked separately below, against the file that owns them.
    text_ids = set()
    for m in re.finditer(r'\{\s*"[^"]*"\s*,\s*(MI_TEXT)\s*,\s*(SET_[A-Z0-9_]+)', menu):
        text_ids.add(m.group(2))
    if not ids:
        print("check_menu_setters FAILED: parsed ZERO value controls — the tree format changed")
        return 1

    # EVERY value control needs an explicit case. A control with no driver yet must say so IN CODE
    # (`case SET_X: ... return SETAP_UNIMPL;`) rather than fall through to `default` — no allowlist
    # here and none needed, because the source itself carries the statement.
    for sid in sorted(ids):
        checked += 1
        if not re.search(r'case\s+' + sid + r'\s*:', apply_):
            errs.append("%s has a control but NO `case %s:` in settings_apply.inc.c. Add one — even "
                        "an explicit `return SETAP_UNIMPL;` — so the intent is in the code, not in "
                        "someone's memory." % (sid, sid))

    # EVERY MI_INFO ROW MUST HAVE SOMEBODY TO ANSWER IT.
    #
    # mr_info() answers an id it does not recognise with "" — so an INFO row whose id is SET_NONE, or whose id nobody
    # handles, renders its LABEL AND AN EMPTY COLUMN. It looks like a deliberate placeholder in the source and like a
    # broken radio on the glass, and MI_INFO ignores OK, so the row also does nothing when pressed. Such rows are found
    # by RENDERING the menu (make screens), not by reading it, because in the source each looks like a reasonable row.
    #
    # The invariant is the strong one — an ANSWER must exist, not merely a non-zero id — because a row pointing at an
    # id nobody handles renders exactly as blank as SET_NONE does.
    # Note: MI_SUBMENU ROWS COUNT TOO. A submenu may carry a SUMMARY id, rendered through the very same mr_info(); an id
    # nobody answers puts a blank column beside the chevron, the identical defect one row-type over. SET_NONE is
    # legitimate HERE — it means "no summary, just the chevron", which is what the root's nine groups deliberately are
    # — so submenu rows are checked only when they actually name one.
    info_ids = re.findall(r'\{\s*"[^"]*"\s*,\s*MI_INFO\s*,\s*([A-Z0-9_]+)', menu)
    sum_ids  = [i for i in re.findall(r'\{\s*"[^"]*"\s*,\s*MI_SUBMENU\s*,\s*([A-Z0-9_]+)', menu)
                if i not in ("SET_NONE", "INF_NONE")]
    if not info_ids:
        print("check_menu_setters FAILED: parsed ZERO MI_INFO rows — the tree format changed, and "
              "an empty list would make this half of the gate vacuous.")
        return 1
    answerers = ""
    for f in ("menu_render.inc.c", "about.inc.c"):
        p = fwsrc.path(f)
        if os.path.exists(p):
            answerers += strip_comments(open(p).read())
    for iid in sorted(set(info_ids) | set(sum_ids)):
        checked += 1
        if iid in ("SET_NONE", "INF_NONE"):
            errs.append("an MI_INFO row carries %s, so mr_info() returns \"\" and the row draws a "
                        "LABEL AND NOTHING ELSE. Give it an INF_* id and a case, or delete the row "
                        "— a row that names a fact and declines to state it is worse than absent."
                        % iid)
        elif not re.search(r'case\s+' + iid + r'\s*:', answerers):
            errs.append("MI_INFO row id %s has no `case %s:` in menu_render.inc.c or about.inc.c, "
                        "so mr_info() falls through and the row renders BLANK." % (iid, iid))

    # the dual shadows
    for sid, needed in DUAL.items():
        if sid not in ids:
            continue
        m = re.search(r'case\s+' + sid + r'\s*:(.*?)return\s+SETAP_', apply_, re.S)
        if not m:
            errs.append("%s: no apply case to check for its second shadow" % sid); continue
        body = m.group(1)
        if sid in SETTERS and re.search(r"\b%s\s*\(" % SETTERS[sid][1], body):
            sf, sn = SETTERS[sid]
            sp = fwsrc.path(sf)
            ssrc = strip_comments(open(sp).read()) if os.path.exists(sp) else ""
            sm = re.search(r"static\s+void\s+%s\s*\([^)]*\)\s*\{(.*?)\n\}" % sn, ssrc, re.S)
            if not sm:
                errs.append("%s delegates to %s(), which is not found in %s" % (sid, sn, sf)); continue
            body = sm.group(1)
        checked += 1
        for g in needed:
            # `=(?!=)`: a COMPARISON `g == v` must not read as the write the rule asks for
            if not re.search(r'\b' + g + r'\s*=(?!=)', body):
                errs.append("%s writes %s but NOT %s — radio_cfg_load mirrors both, and the PTT "
                            "path reads the g_pttp_ copy. Encryption would read On while PTT "
                            "transmits in the CLEAR." % (sid, ", ".join(x for x in needed if x != g), g))

    # TEXT controls go through a DIFFERENT chokepoint (menu_get_text/menu_set_text in settings.inc.c), invisible to the
    # loop above. Note: CHECK EACH FUNCTION SEPARATELY. "mentioned somewhere in the file" is too weak: it passes when
    # the id is in the GETTER but not the SETTER (the editor seeds correctly and never saves) or the reverse (it saves
    # but always seeds blank).
    spath = fwsrc.path("settings.inc.c")
    settings = strip_comments(open(spath).read()) if os.path.exists(spath) else ""

    def fnbody(fn):
        m2 = re.search(r'\b' + fn + r'\s*\([^)]*\)\s*\{', settings)
        if not m2:
            return None
        i = settings.rindex("{", 0, m2.end()); depth = 0
        for j in range(i, len(settings)):
            if settings[j] == "{": depth += 1
            elif settings[j] == "}":
                depth -= 1
                if depth == 0: return settings[i:j]
        return None

    if text_ids:
        gb, sb = fnbody("menu_get_text"), fnbody("menu_set_text")
        for fn, b in (("menu_get_text", gb), ("menu_set_text", sb)):
            if b is None:
                errs.append("settings.inc.c has no %s() but the tree has MI_TEXT control(s)" % fn)
        for sid in sorted(text_ids):
            checked += 1
            if gb is not None and not re.search(r'\b' + sid + r'\b', gb):
                errs.append("%s: menu_get_text() does not handle it — the editor would seed BLANK, "
                            "silently discarding the value the operator meant to edit." % sid)
            if sb is not None and not re.search(r'\b' + sid + r'\b', sb):
                errs.append("%s: menu_set_text() does not handle it — typing a name goes nowhere."
                            % sid)

    # ── 3. every value control must be READABLE and CLASSIFIED for persistence ─────────────────
    # settings_store.inc.c holds the inverse of the apply (settings_read_one) and the "may this be
    # replayed at boot" table (settings_persistable). A control absent from either is silent: the
    # first makes the menu show a default instead of the real value AND persist that default; the
    # second makes the setting quietly stop surviving reboots.
    stpath = fwsrc.path("settings_store.inc.c")
    if not os.path.exists(stpath):
        errs.append("settings_store.inc.c is missing — nothing persists the menu shadow")
    else:
        store = strip_comments(open(stpath).read())

        def body_of(src, fn):
            m2 = re.search(r'\b' + fn + r'\s*\([^)]*\)\s*\{', src)
            if not m2:
                return None
            i = src.rindex("{", 0, m2.end()); depth = 0
            for j in range(i, len(src)):
                if src[j] == "{": depth += 1
                elif src[j] == "}":
                    depth -= 1
                    if depth == 0: return src[i:j]
            return None

        rb, pb = body_of(store, "settings_read_one"), body_of(store, "settings_persistable")
        for fn, b in (("settings_read_one", rb), ("settings_persistable", pb)):
            if b is None:
                errs.append("settings_store.inc.c has no %s() — the menu cannot be seeded or "
                            "persisted" % fn)
        for sid in sorted(ids):
            checked += 1
            if rb is not None and not re.search(r'case\s+' + sid + r'\s*:', rb):
                errs.append("%s: no `case %s:` in settings_read_one() — the menu would display and "
                            "SAVE this control's default instead of its real value, and the editor "
                            "would seed from that default." % (sid, sid))
            if pb is not None and not re.search(r'case\s+' + sid + r'\s*:', pb):
                errs.append("%s: no `case %s:` in settings_persistable() — it falls to `default:` "
                            "and silently stops surviving a reboot. State the intent in code, even "
                            "if the answer is `return 0;`." % (sid, sid))

    if errs:
        print("check_menu_setters FAILED:")
        for e in errs: print("   " + e)
        return 1
    print("check_menu_setters: PASS — %d check(s) over %d value + %d text control(s): apply case, "
          "both PTT shadows, read-back and persistence classification"
          % (checked, len(ids), len(text_ids)))
    return 0



def selftest():
    """Fault injection via the shared gateproof harness — a control with no driver / one shadow."""
    import gateproof
    return gateproof.prove(__file__, [
        ("a menu control whose apply case is gone", "settings_apply.inc.c",
         "case SET_SQUELCH:   g_sql_lvl       = (uint8_t)c->val; settings_defer(SET_SQUELCH, c->val); return SETAP_OK;",
         ""),
        # The dual-shadow rule: SET_ENCRYPT must write BOTH, or the screen says ENCRYPTED while a
        # PTT press goes out in the clear. Same defect class as check_enc_shadows, at the menu.
        # (The second shadow is on the CONTINUATION line — a probe that only edits the `case` line leaves it intact and
        # proves nothing.)
        ("SET_ENCRYPT writing only ONE of its two shadows (its setter)", "call_wire.inc.c",
         "    else { g_enc_on = enc; g_pttp_enc = enc; }", "    else { g_enc_on = enc; }"),
        ("SET_ENCRYPT bypassing its setter with one shadow", "settings_apply.inc.c",
         "case SET_ENCRYPT:   enc_set_operator((uint8_t)(c->val ? 1u : 0u));", "case SET_ENCRYPT:   g_enc_on = (uint8_t)(c->val ? 1u : 0u);"),
        ("SET_TX_POWER writing only ONE of its two shadows", "settings_apply.inc.c",
         "                        g_pttp_pl = g_tx_pl;                      return SETAP_OK;",
         "                                                                  return SETAP_OK;"),
        ("SET_COLOUR_CODE writing only ONE of its two shadows (its setter)", "pair_wire.inc.c",
         "    g_pttp_cc = cc;\n}", "\n}"),
        ("SET_COLOUR_CODE bypassing its setter with one shadow", "settings_apply.inc.c",
         "case SET_COLOUR_CODE: pair_cc_set_operator((uint8_t)(c->val & 0x0Fu));", "case SET_COLOUR_CODE: g_dmr_cc = (uint8_t)(c->val & 0x0Fu);"),
        ("the second shadow only COMPARED (==), not written", "settings_apply.inc.c",
         "                        g_pttp_pl = g_tx_pl;                      return SETAP_OK;",
         "                        (void)(g_pttp_pl == g_tx_pl);             return SETAP_OK;"),
        # the blank-INFO-row class: both shapes render a label beside an empty column, and neither is visible by reading
        # the tree. Note: MINIMAL ANCHOR ON PURPOSE (the id alone, on Status > Last Hop): a row's whole initialiser as
        # the anchor rots the first time that row gains a help string — an unrelated edit.
        ("an MI_INFO row reverted to SET_NONE", "menu.inc.c",
         "MI_INFO, INF_FH_LAST,", "MI_INFO, SET_NONE,"),
        ("an MI_INFO row pointing at an id NOBODY answers", "menu_render.inc.c",
         "    case INF_FH_LAST:", "    case INF__END:"),
        # the same class one row-type over: a submenu summary nobody answers. System > About carries one, so the mutant
        #   points it at an id no unit answers.
        ("a submenu SUMMARY id that nothing answers", "menu.inc.c",
         '{ "About",       MI_SUBMENU, INF_AB_BUILD, PG_ABOUT,',
         '{ "About",       MI_SUBMENU, INF__END, PG_ABOUT,'),
        # POSITIVE CONTROL: a submenu with NO summary is legitimate — it is just a chevron (the
        #   root's nine groups are all SET_NONE). Failing that would force every submenu to invent one.
        ("...a submenu with no summary at all (just a chevron)", "menu.inc.c",
         '{ "About",       MI_SUBMENU, INF_AB_BUILD, PG_ABOUT,',
         '{ "About",       MI_SUBMENU, SET_NONE, PG_ABOUT,', False),
        # POSITIVE CONTROL: about.inc.c is the OTHER legitimate answerer. If the gate only looked
        #   at menu_render.inc.c it would condemn all eleven About rows, which is the shape that
        #   gets a gate switched off on the day it lands.
        ("...an About row, answered in about.inc.c not menu_render", "menu.inc.c",
         '{ "Build",       MI_INFO,   INF_AB_BUILD,      0, 0,0 },',          # rows carry no lo/hi/step
         '{ "Build",       MI_INFO,   INF_AB_UPTIME,     0, 0,0 },', False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

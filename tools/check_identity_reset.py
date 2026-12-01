#!/usr/bin/env python3
"""check_identity_reset — a per-field `default` must never erase the SHARED identity page.

The radio NAME and the DMR IDENTITY (id, TG, group/private) share one config record. A `name default` or `dmrid
default` that clears the whole record silently resets the DMR identity when relabelling a provisioned radio, and each
command prints only its own field, concealing it — a real loss with nothing on screen to say so.

THE INVARIANT: the identity record may only ever be written through rid_write_cfg(), the single writer that preserves
whichever field the caller is not changing. The record lives in the NAND settings store (object NVO_RID, flash.inc.c
nvs_*); the internal page (RID_CFG_ADDR) is retired — erased once by nv_retired_erase_step, checked by check_flash_map
rule 10. So the identity object is written ONLY by rid_write_cfg, ONLY as the full record, and never deleted (nvs_del,
or nvs_put of length 0 = the store's delete) — by name, by its number, through a cast or an alias.

Note: This does NOT forbid a genuine factory reset. It forbids one hiding inside a per-field `default`. A deliberate
whole-record erase should be its own command, named as such, and would need this check updated with that exception
stated — which is the point: it becomes a decision, not an accident.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
SRC  = fwsrc.path("radio_id.inc.c")


def main():
    if not os.path.exists(SRC):
        print("check_identity_reset: radio_id.inc.c not found — refusing to pass vacuously"); return 1
    t = open(SRC, errors="replace").read()
    code = re.sub(r"/\*.*?\*/", "", t, flags=re.S)
    code = re.sub(r"//.*", "", code)
    bad = []
    # the identity object at the store: every nvs_put / nvs_put_sealed / nvs_del whose object argument is NVO_RID (by
    # name, through a cast or a macro alias, or by its number from nvobj.h) must be rid_write_cfg's ONE full-record put.
    # A delete — nvs_del, or a put of length 0 — anywhere loses both the name and the DMR ID.
    ob = open(fwsrc.path("nvobj.h"), errors="replace").read()
    om = re.search(r"\bNVO_RID\s*=\s*(\d+)", ob)
    rid_num = int(om.group(1)) if om else None
    if rid_num is None:
        bad.append("nvobj.h has no NVO_RID — the identity-object rule cannot be checked")

    def first_arg(c, i):
        d = 0; j = i
        while j < len(c):
            ch = c[j]
            if ch in "([{": d += 1
            elif ch in ")]}":
                if d == 0: return c[i:j]
                d -= 1
            elif ch == "," and d == 0: return c[i:j]
            j += 1
        return c[i:]
    srcs = {}
    for f in fwsrc.names():
        if not (f.endswith(".inc.c") or f.endswith(".c") or f.endswith(".h")) or f.endswith("host.c"):
            continue
        srcs[f] = re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", open(fwsrc.path(f), errors="replace").read(), flags=re.S))
    aliases = {m.group(1) for c2 in srcs.values()
               for m in re.finditer(r"^\s*#define\s+(\w+)\s+\(?\s*NVO_RID\s*\)?\s*$", c2, re.M)}

    def is_rid(expr):
        e = re.sub(r"\(\s*u?int\d*_t\s*\)|\(\s*unsigned\s*\)", "", expr).strip()
        while e.startswith("(") and e.endswith(")"): e = e[1:-1].strip()
        if re.fullmatch(r"NVO_RID|%s" % "|".join(sorted(aliases)) if aliases else r"NVO_RID", e): return True
        mm2 = re.fullmatch(r"(0[xX][0-9A-Fa-f]+|\d+)[uUlL]*", e)
        return bool(mm2) and rid_num is not None and int(mm2.group(1), 0) == rid_num
    writes = []
    for f, c2 in srcs.items():
        for m in re.finditer(r"\b(nvs_put|nvs_put_sealed|nvs_del)\s*\(", c2):
            ls = c2.rfind("\n", 0, m.start()) + 1
            if re.match(r"\s*(?:static\s+)?(?:inline\s+)?\w+\s+$", c2[ls:m.start()]):
                continue                                  # the definition / a prototype, not a call
            arg = first_arg(c2, m.end())
            if not is_rid(arg):
                continue
            hdr = list(re.finditer(r"^static [\w \t*]*?\b(\w+)\(", c2[:m.start()], re.M))
            fn = hdr[-1].group(1) if hdr else "?"
            d, j = 0, m.end()                             # the call itself, to its matching ')'
            while j < len(c2) and (c2[j] != ")" or d):
                d += {"(": 1, ")": -1}.get(c2[j], 0); j += 1
            writes.append((f, fn, " ".join(c2[m.start():j + 1].split())))
    ok_put = [w for w in writes if w[:2] == ("radio_id.inc.c", "rid_write_cfg") and w[2] == "nvs_put(NVO_RID, RID_VER, &c, sizeof c)"]
    for w in writes:
        if w not in ok_put:
            bad.append("%s %s() writes or deletes the identity object outside rid_write_cfg's full-record put (%s) — the name "
                       "and the DMR identity are ONE record" % (w[0], w[1], w[2][:70]))
    if len(ok_put) != 1:
        bad.append("rid_write_cfg does not write the identity object exactly once as the full record "
                   "(nvs_put(NVO_RID, RID_VER, &c, sizeof c)) — found %d" % len(ok_put))
    # Note: TOKEN, NOT SUBSTRING — `if "rid_write_cfg" not in code` is satisfied by a rename to rid_write_cfg_x, because
    # the new name CONTAINS the old one: the single-writer invariant could be dissolved and the gate would still pass
    # (R-C5). Require a DEFINITION, as a whole token.
    if not re.search(r"\brid_write_cfg\s*\(", code):
        bad.append("rid_write_cfg() is gone — the single-writer invariant this check relies on no "
                   "longer holds; re-derive the rule before editing this gate away")
    # a failed write must not put the torn record's DEFAULTS in use (rid_load in the mismatch branch), and the console
    # persist must not copy the live identity into the prefs when the ID write failed. The store reads every entry back:
    # a put it did not commit returns 0 BEFORE rid_load (the previous record stays)
    w = re.search(r"static int rid_write_cfg\(const char \*name\)\{(.*?)\n\}", code, re.S)
    if not w or not re.search(r"if\(!nvs_put\(NVO_RID, RID_VER, &c, sizeof c\)\) return 0;\s*rid_load\(\);\s*return 1;", w.group(1)):
        bad.append("rid_write_cfg's readback-mismatch branch reloads the torn page (rid_load) or no longer returns 0 — "
                   "a failed write puts the DEFAULT ID + name in use")
    dp = re.search(r"static int dmrid_persist\([^)]*\)\{(.*?)\n\}", code, re.S)
    if not dp or not re.search(r"int pok = ok \? prefs_save\(\) : 0;", dp.group(1)):
        bad.append("dmrid_persist saves the menu prefs even when the ID page failed — the live (default) ID overwrites "
                   "the one good two-bank copy")
    # ONE DMR ID range for the console and the menu: a console ID the menu shadow cannot hold would be replaced by the
    # stale shadow at the next prefs_save (replayed last at boot). `name default` reports its save.
    pd = re.search(r"static uint32_t parse_dmrid\(const char \*s, int \*ok\)\{(.*?)\n\}", code, re.S)
    if not pd or "return parse_num(" in pd.group(1) or not re.search(r"if\(any && \(v < DMR_ID_MIN \|\| v > DMR_ID_MAX\)\)\{ \*ok=0; return 0; \}\s*\*ok=any; return v;", pd.group(1)):
        bad.append("parse_dmrid accepts a DMR ID outside the menu's DMR_ID_MIN..MAX (either spelling) — it reverts at the next "
                   "boot")
    dd = re.search(r"static uint32_t rid_default_dmr_id\(void\)\{(.*?)\n\}", code, re.S)
    if not dd or "if(d > DMR_ID_MAX)" not in dd.group(1):
        bad.append("rid_default_dmr_id can derive an ID above DMR_ID_MAX — the menu cannot hold it")
    menu = re.sub(r"/\*.*?\*/", "", open(fwsrc.path("menu.inc.c"), errors="replace").read(), flags=re.S)
    # a row may carry trailing fields (help, confirm, modes) after the step: match the bound + step only
    if len(re.findall(r"\bDMR_ID_MIN, DMR_ID_MAX, 1u\b", menu)) != 2 or re.search(r"\b16776415u?\s*,", menu):
        bad.append("menu.inc.c: Talk Group / Radio ID do not both use DMR_ID_MIN..DMR_ID_MAX (a literal bound is a second copy, "
                   "U5-2)")
    if not re.search(r"if\(!rid_save\(dn\)\)\{", code):
        bad.append("`name default` ignores rid_save()'s verdict — a write that did not verify prints \"reset\"")
    # the ID record is not written mid-call (an IRQ-off erase), from the menu or the console, and a failure is said
    sn = re.search(r"static int rid_set_name\(const char \*s\)\s*\{(.*?)\n\}", code, re.S)
    if not sn or not re.search(r"if \(rid_busy\(\)\) \{ ui_notify\(UI_WARN,[^;]*\); return 0; \}", sn.group(1)) \
            or not re.search(r"if \(!rid_write_cfg\(s\)\) \{ ui_notify\(UI_WARN,[^;]*\); return 0; \}", sn.group(1)):
        bad.append("rid_set_name (the menu's Name edit) writes the ID page during a call, or fails silently")
    cn = re.search(r"static void cmd_name\(int argc, char \*argv\[\]\)\{(.*?)\n\}", code, re.S)
    if not cn or not re.search(r"if\(rid_busy\(\)\)\{ puts_\(", cn.group(1)):
        bad.append("`name` writes the ID page during a call — the menu refuses it (R-U1)")
    # and the other console flash writers: `dmrid` (the same ID record), `cfg wipe` and `plan save`
    for f2, pat, what in (("radio_id.inc.c", r"if\(rid_busy\(\)\)\{ puts_\(\"dmrid: refused", "`dmrid`"),
                          ("control.inc.c", r"if\(rid_busy\(\)\)\{ puts_\(\"cfg wipe: refused", "`cfg wipe`"),
                          ("bandplan_store.inc.c", r"if\(rid_busy\(\)\)\{ puts_\(\"plan NOT saved: a call is up", "`plan save`")):
        t2 = re.sub(r"/\*.*?\*/", "", open(fwsrc.path(f2), errors="replace").read(), flags=re.S)
        if not re.search(pat, t2):
            bad.append("%s writes flash during a call (an IRQ-off erase mid-over/mid-RX) — refuse it while rid_busy()" % what)
    if bad:
        print("check_identity_reset FAILED:")
        for b in bad: print("   " + b)
        print("   ⇒ a per-field `default` must write the computed UID default into ITS OWN field via "
              "rid_save()/rid_save_dmr() and keep the rest. See radio_id.inc.c.")
        return 1
    print("identity reset: the identity object is written only by rid_write_cfg (the full record) and never deleted")
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the erase-the-shared-record defect, re-created."""
    import gateproof
    return gateproof.prove(__file__, [
        # THE defect: an erase-only write to the shared record — what a per-field `default` must never do. Relabelling
        # a provisioned radio would silently reset its DMR identity.
        ("an erase-only write to the shared identity record", "radio_id.inc.c", None,
         "\nstatic void zz_selftest_clear(void){ (void)nvs_del(NVO_RID); }\n"),
        # The gate's second check is a tripwire on its own premise: it relies on rid_write_cfg being
        # the ONE flash writer, so if that function goes, the rule must be re-derived rather than
        # silently kept. Renaming it takes three edits — declaration, definition, call — and a probe
        # that changed only the definition left the token in the file and proved nothing. All five
        # CODE occurrences are renamed and the three PROSE ones are deliberately left, so this also
        # shows a comment cannot keep the tripwire alive on its own (the gate strips comments first).
        ("the single-writer invariant renamed away", "radio_id.inc.c",
         ["static int rid_write_cfg(const char *name);",
          "static int rid_write_cfg(const char *name){",
          "if (!rid_write_cfg(s)) {",
          "return rid_write_cfg(name);",
          "return rid_write_cfg((const char*)0);"],
         ["static int rid_wr_x(const char *name);",
          "static int rid_wr_x(const char *name){",
          "if (!rid_wr_x(s)) {",
          "return rid_wr_x(name);",
          "return rid_wr_x((const char*)0);"]),
        ("the record written from another unit", "misc_cmds.inc.c", None,
         "\nstatic void zz_g10(const uint8_t *c){ (void)nvs_put(NVO_RID, RID_VER, c, 40u); }\n"),
        ("the record deleted by its number", "channels.inc.c", None,
         "\nstatic void zz_g10b(void){ (void)nvs_del(0u); }\n"),
        ("the record deleted through a cast", "misc_cmds.inc.c", None,
         "\nstatic void zz_gx3a(void){ (void)nvs_del((uint32_t)NVO_RID); }\n"),
        ("a macro alias of the record", "channels.inc.c", None,
         "\n#define ZZ_ID_OBJ (NVO_RID)\nstatic void zz_gx3d(void){ (void)nvs_del(ZZ_ID_OBJ); }\n"),
        ("...a delete of ANOTHER object (positive control: must PASS)", "channels.inc.c", None,
         "\nstatic void zz_gx3e(void){ (void)nvs_del(NVO_PREFS); }\n", False),
        ("the console takes an ID above the menu's range", "radio_id.inc.c",
         "    if(any && (v < DMR_ID_MIN || v > DMR_ID_MAX)){ *ok=0; return 0; }\n", ""),
        ("the hex spelling skips the range", "radio_id.inc.c",
         "{ v = parse_num(s, ok); any = *ok; }", "return parse_num(s, ok);"),
        ("the default ID can leave the range", "radio_id.inc.c",
         "    if(d > DMR_ID_MAX) d &= 0x007FFFFFu;", ""),
        ("the menu bound is a literal again", "menu.inc.c",
         # a numeric setting's bounds live once, in menu.inc.c MENU_BOUNDS (not on its rows)
         "    { SET_TALKGROUP,   DMR_ID_MIN, DMR_ID_MAX, 1u },", "    { SET_TALKGROUP,   1u, 16776415u, 1u },"),
        ("`name default` ignores the save", "radio_id.inc.c",
         "          if(!rid_save(dn)){", "          rid_save(dn); if(0){"),
        ("dmrid writes mid-call", "radio_id.inc.c", "    if(rid_busy()){ puts_(\"dmrid: refused", "    if(0){ puts_(\"dmrid: refused"),
        ("cfg wipe mid-call", "control.inc.c", "        if(rid_busy()){ puts_(\"cfg wipe: refused", "        if(0){ puts_(\"cfg wipe: refused"),
        ("plan save mid-call", "bandplan_store.inc.c", "        if(rid_busy()){ puts_(\"plan NOT saved: a call", "        if(0){ puts_(\"plan NOT saved: a call"),
        ("the menu Name edit writes mid-call", "radio_id.inc.c",
         "    if (rid_busy()) { ui_notify(UI_WARN, \"NAME: NOT IN A CALL\"); return 0; }\n", ""),
        ("the menu Name edit fails silently", "radio_id.inc.c",
         "    if (!rid_write_cfg(s)) { ui_notify(UI_WARN, \"NAME NOT SAVED\"); return 0; }", "    if (!rid_write_cfg(s)) return 0;"),
        ("`name` writes mid-call", "radio_id.inc.c",
         "    if(rid_busy()){ puts_(\"name: refused", "    if(0){ puts_(\"name: refused"),
        ("a failed write reloads the defaults", "radio_id.inc.c",
         "    if(!nvs_put(NVO_RID, RID_VER, &c, sizeof c)) return 0;", "    if(!nvs_put(NVO_RID, RID_VER, &c, sizeof c)){ rid_load(); return 0; }"),
        ("the prefs copy is saved over a failed ID page", "radio_id.inc.c",
         "    int pok = ok ? prefs_save() : 0;", "    int pok = prefs_save();"),
        ("the erase-only write spelled as a zero-length put", "radio_id.inc.c", None,
         "\nstatic void zz_selftest_clear_u(void){ (void)nvs_put(NVO_RID, RID_VER, 0, 0u); }\n"),
        ("a second full-record write beside the writer", "radio_id.inc.c", None,
         "\nstatic void zz_selftest_two(const rid_cfg_t *c){ (void)nvs_put(NVO_RID, RID_VER, c, sizeof *c); }\n"),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

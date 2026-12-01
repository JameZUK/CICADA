#!/usr/bin/env python3
"""check_panel_owner — the dashboard renderer must YIELD the panel to an open menu view.

Two painters drive one panel, and without arbitration the menu renders and is then overwritten on the screen:

    main.c's REPL idle  -> ui_tick() every 30 ms (~33 Hz)   paints the DASHBOARD
    menu_tick()         -> menu_paint_now() every 50 ms     paints the MENU

A comment asserting "a view OWNS the panel while it is up" is not an interlock. Because every painter funnels through
ui_tick (the REPL idle, the RX service render in mode_dmr, the heartbeat, `dash`), the guard lives in one function and
covers all of them.

WHAT IT CHECKS
  1. ui_main() is called from EXACTLY ONE function — if a second caller appears, the "one renderer"
     premise is gone and this gate's single-guard reasoning no longer holds.
  2. that function tests menu_owns_panel() BEFORE it calls ui_main(), in source order.
  3. menu_owns_panel() considers BOTH view kinds: the tree (menu_is_open) and the full-screen About
     views (g_menu_view) — the latter write RAW PIXELS and are even less tolerant of a cell flush.

It is deliberately a SOURCE check: the defect was a missing guard, not a wrong number, and no
run-time host test reproduces a 33 Hz-vs-20 Hz repaint race.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

SRC = pathlib.Path(fwsrc.MON)


def functions(text):
    lines, out, cur, start = text.splitlines(), [], None, 0
    for i, l in enumerate(lines):
        if re.match(r"^[A-Za-z_].*\)\s*\{\s*$", l) and "(" in l:
            if cur is not None:
                out.append((cur, "\n".join(lines[start:i])))
            m = re.search(r"([A-Za-z_][A-Za-z_0-9]*)\s*\(", l)
            cur, start = (m.group(1) if m else l.strip()), i
    if cur is not None:
        out.append((cur, "\n".join(lines[start:])))
    return out


# Two traps for the scan, each caught by the selftest's live-tree case (a gate that only ever sees synthetic input has
# not met the code it guards):
#   * the DEFINITION of ui_main() would be counted as a CALLER of itself, because the body slice starts
#     at the definition line. Skip the function whose own name is the one being looked for.
#   * menu_owns_panel() is written as a ONE-LINER (`static int f(void) { return ...; }`), and
#     functions() only recognises a definition whose line ENDS in `{`. Find it by regex over the
#     whole file instead of through the splitter.
OWNER_DEF = re.compile(r"\bmenu_owns_panel\s*\([^)]*\)\s*\{(.*?)\}", re.S)


def main():
    callers, guard_ok, owner_body = [], False, ""
    for path in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))):
        text = path.read_text()
        m = OWNER_DEF.search(text)
        if m:
            owner_body = m.group(1)
        for name, body in functions(text):
            stripped = re.sub(r"/\*.*?\*/", " ", body, flags=re.S)
            stripped = re.sub(r"//[^\n]*", " ", stripped)
            if not re.search(r"\bui_main\s*\(", stripped):
                continue
            if name == "ui_main":
                continue          # its own definition is not a call site
            callers.append("%s:%s" % (path.name, name))
            g = stripped.find("menu_owns_panel")
            c = stripped.find("ui_main")
            if 0 <= g < c:
                guard_ok = True

    rc = 0
    print("  ui_main() callers: %s" % (", ".join(callers) or "NONE"))
    if len(callers) != 1:
        print("⛔ ui_main() must have EXACTLY ONE caller (found %d). The 'ONE renderer' premise is"
              % len(callers))
        print("   what makes a single ownership guard sufficient; a second caller reopens the hole.")
        rc = 1
    if not guard_ok:
        print("⛔ the renderer calls ui_main() WITHOUT first testing menu_owns_panel().")
        print("   An open menu will be painted over by the dashboard — operator-visible as a menu")
        print("   that 'renders but then gets overwritten'. Add `if (menu_owns_panel()) return;`")
        print("   BEFORE the ui_main() call, not at the call sites of ui_tick().")
        rc = 1
    if not owner_body:
        print("⛔ menu_owns_panel() is missing entirely.")
        rc = 1
    else:
        for need, why in (("menu_is_open", "the menu TREE"),
                          ("g_menu_view", "the full-screen About views (raw pixels)")):
            if need not in owner_body:
                print("⛔ menu_owns_panel() does not consider %s (%s)." % (need, why))
                rc = 1
    if rc == 0:
        print("check_panel_owner: OK — one renderer, and it yields the panel to an open menu")
    return rc


def selftest():
    """Fault injection: break each half of the invariant and confirm the gate says so."""
    import textwrap
    CASES = [
        ("renderer with the guard (the fix)", False, """
            static void ui_tick(void){
                if (menu_owns_panel()) return;
                ui_state st;
                ui_main(&st);
            }
        """),
        ("renderer with NO guard (the operator's bug)", True, """
            static void ui_tick(void){
                ui_state st;
                ui_main(&st);
            }
        """),
        ("guard present but AFTER the paint (useless)", True, """
            static void ui_tick(void){
                ui_state st;
                ui_main(&st);
                if (menu_owns_panel()) return;
            }
        """),
        ("guard only in a COMMENT (a comment is not an interlock)", True, """
            static void ui_tick(void){
                /* menu_owns_panel() is checked elsewhere */
                ui_state st;
                ui_main(&st);
            }
        """),
    ]
    bad = 0
    for name, expect_fail, body in CASES:
        src = textwrap.dedent(body).lstrip()
        hit = True
        for fn, fbody in functions(src):
            stripped = re.sub(r"/\*.*?\*/", " ", fbody, flags=re.S)
            if re.search(r"\bui_main\s*\(", stripped):
                g, c = stripped.find("menu_owns_panel"), stripped.find("ui_main")
                if 0 <= g < c:
                    hit = False
        ok = (hit == expect_fail)
        print("  %-52s -> %s" % (name, ("caught" if hit else "correctly allowed") if ok else
                                 ("*** FALSE POSITIVE ***" if hit else "*** NOT CAUGHT ***")))
        bad += 0 if ok else 1
    print("  %-52s -> %s" % ("the live tree passes", "clean" if main() == 0 else "*** FAILING ***"))
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

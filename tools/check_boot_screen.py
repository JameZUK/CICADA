"""check_boot_screen — the MENU-held boot-log escape hatch must keep working.

The default boot screen is the CICADA splash, and the per-step boot CONSOLE is reached by holding MENU (GREEN) at
power-on. That console is not decoration: its per-step timings are how boot regressions get caught. If the escape
hatch silently stops working, the diagnostics are gone and nothing says so — the radio just boots to a pretty picture.

None of this is host-testable: ui.inc.c cannot be compiled standalone (menurenderhost.c mirrors it
for exactly that reason), so these are source invariants checked statically.

WHAT IT PINS
  1. ui_boot_begin() still takes a `verbose` parameter, and main.c still computes it from a HELD
     key rather than hardcoding it — a hardcoded 0 or 1 would disable one mode permanently.
  2. the non-verbose path calls splash_draw() and RETURNS before lcd_fill()/ui_flush(). Falling
     through would clear the splash immediately: ui_boot_begin forces every cell dirty and ends with
     ui_flush(), so anything drawn before that is repainted over in milliseconds — invisible, not
     merely brief.
  3. the non-verbose path leaves g_ui_boot_on = 0, because that flag is what makes every
     ui_boot_step/note/done/end a no-op. Setting it would draw console rows over the splash.
  4. the verbose choice uses km_held_has() — a TOKEN-exact match. A plain substring test would
     start matching wrongly the moment a key name becomes a substring of another.

Order-only prerequisite of `make` (target: bootscreencheck).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
def strip_comments(src):
    """Comments are prose, not code: the splash branch's COMMENT says "No lcd_fill, no banner, no ui_flush", and a gate
    that greps raw text checks what the author wrote ABOUT the code, not the code. Line count is preserved."""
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


def body_of(src, sig_re):
    m = re.search(sig_re, src)
    if not m:
        return None
    i = src.index("{", m.end() - 1)
    depth = 0
    for j in range(i, len(src)):
        if src[j] == "{": depth += 1
        elif src[j] == "}":
            depth -= 1
            if depth == 0: return src[i:j + 1]
    return None


def main():
    errs = []
    ui   = strip_comments(open(fwsrc.path("ui.inc.c"), errors="ignore").read())
    mainc= strip_comments(open(fwsrc.path("main.c"),   errors="ignore").read())
    panel= strip_comments(open(fwsrc.path("panel.inc.c"), errors="ignore").read())

    # 1. the parameter still exists, and the caller still derives it from a held key
    if not re.search(r'ui_boot_begin\s*\(\s*const char \*build,\s*const char \*sn,\s*int verbose\s*\)', ui):
        errs.append("ui_boot_begin() no longer takes `verbose` — the boot-log escape hatch is gone")
    # the build string is BUILD_VER_SHOWN ("<hash> FAULT" on a fault build); check_build_stamp owns that half — this
    # gate owns `verbose`
    m = re.search(r'ui_boot_begin\s*\(\s*BUILD_VER_SHOWN\s*,\s*sn\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)', mainc)
    if not m:
        errs.append("main.c does not call ui_boot_begin(BUILD_VER_SHOWN, sn, <variable>) — a hardcoded "
                    "0 or 1 would permanently disable one of the two boot screens")
    else:
        var = m.group(1)
        if not re.search(r'int\s+' + var + r'\s*=\s*km_held_has\s*\(', mainc):
            errs.append("main.c computes `%s` some way other than km_held_has(...) — a substring "
                        "test would mis-match as soon as one key name contains another" % var)
        if not re.search(r'km_held_has\s*\(\s*held\s*,\s*"GREEN"\s*\)', mainc):
            errs.append('the boot-log key is no longer GREEN (the MENU key that opens the menu in '
                        'menu_render.inc.c) — if that moved, move it in both places')

    if "static int km_held_has" not in panel:
        errs.append("panel.inc.c no longer defines km_held_has()")

    # 2/3. the non-verbose path: splash, no clear, early return, console left off
    b = body_of(ui, r'static void ui_boot_begin\s*\([^)]*\)\s*\{')
    if b is None:
        errs.append("could not parse ui_boot_begin() — format changed, this gate is now blind")
    else:
        m2 = re.search(r'if\s*\(\s*!\s*verbose\s*\)\s*\{(.*?)\n    \}', b, re.S)
        if not m2:
            errs.append("ui_boot_begin() has no `if(!verbose){...}` splash branch")
        else:
            branch = m2.group(1)
            if "splash_draw()" not in branch:
                errs.append("the !verbose branch does not call splash_draw() — the default boot "
                            "would show nothing")
            if not re.search(r'g_ui_boot_on\s*=\s*0', branch):
                errs.append("the !verbose branch does not clear g_ui_boot_on — that flag is what "
                            "makes ui_boot_step/note/done no-ops; console rows would be drawn over "
                            "the splash")
            if not re.search(r'\breturn\s*;', branch):
                errs.append("the !verbose branch does not RETURN. Falling through reaches "
                            "lcd_fill() and the closing ui_flush(), which repaint every cell — the "
                            "splash would be wiped within milliseconds. That is the exact bug the "
                            "first implementation had.")
            if "lcd_fill" in branch or "ui_flush" in branch:
                errs.append("the !verbose branch clears or flushes the screen; the splash must "
                            "survive until the main UI takes over")

    if errs:
        print("check_boot_screen FAILED:")
        for e in errs: print("   " + e)
        return 1
    print("check_boot_screen: PASS — MENU(GREEN)-held selects the boot console; the default path "
          "draws the splash, returns early, and leaves the console off")
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the escape hatch disabled two ways."""
    import gateproof
    return gateproof.prove(__file__, [
        ("verbose HARDCODED off — boot console gone forever", "main.c",
         "ui_boot_begin(BUILD_VER_SHOWN, sn, verbose);", "ui_boot_begin(BUILD_VER_SHOWN, sn, 0);"),
        ("verbose HARDCODED on — the splash is gone instead", "main.c",
         "ui_boot_begin(BUILD_VER_SHOWN, sn, verbose);", "ui_boot_begin(BUILD_VER_SHOWN, sn, 1);"),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

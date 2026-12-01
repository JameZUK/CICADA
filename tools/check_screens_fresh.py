#!/usr/bin/env python3
"""check_screens_fresh — the documentation's screenshots must match the code that draws them, and each must be shown.

WHY. assets/screens/*.png are committed so the documentation can show them, and a committed image is a comment
with better production values: it goes stale silently, and nobody notices because it still looks plausible. The
pictures get a machine instead.

It re-runs uirender.c (the firmware's OWN st7735.c + ui.inc.c + splash.inc.c + menu stack against a framebuffer),
converts to PNG the same way `make screens` does, and byte-compares. The renderer is deterministic -- fixed content, a
fake cycle counter that advances 1 ms per read -- so any difference is a real change in what the radio draws.

Fails on: a screen the renderer emits that no reader page SHOWS (an image embed in README.md or a page under docs/), a
changed screen (regenerate with `make screens`), a missing PNG, and a renderer that will not build or that reports
pixels outside their addressed window.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # the private directory's name lives there (a public tree has no such directory)
import glob, re, subprocess, sys, tempfile, filecmp

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
MON  = fwsrc.MON
OUT  = os.path.join(ROOT, "assets", "screens")
# Note: DERIVED FROM uirender.c, NEVER HAND-KEPT. A literal list here would be a third copy of the same names (the
# renderer's emit() calls and the Makefile's convert loop are the others), and a scene added in one place and not the
# others renders nothing and reports success. The renderer is the source; this follows it, so a new scene is gated the
# moment it exists.
def screens():
    src = open(fwsrc.path("uirender.c"), errors="replace").read()
    names = re.findall(r'emit\(\s*"([A-Za-z0-9_]+)"\s*\)', src)
    if not names:
        sys.exit("check_screens_fresh FAILED: parsed ZERO emit() calls from uirender.c — the "
                 "renderer's shape changed, and an empty list would make this gate vacuous.")
    # FAIL CLOSED ON AN emit() THIS PARSER CANNOT READ. Scenes emitted from a loop as emit(STEP[i].name) would otherwise
    # be neither freshness-checked nor reference-checked while everything reports success (17 PNGs produced, 13 known).
    # A parser that silently skips what it cannot understand is worse than one that cannot parse at all, because the
    # gap looks like coverage.
    # Count CALL sites only: strip comments (a comment ABOUT emit() is not a call), and drop the definition.
    code  = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    code  = re.sub(r'//[^\n]*', '', code)
    calls = [m for m in re.finditer(r'\bemit\s*\(', code)
             if not re.search(r'\b(void|int)\s+$', code[:m.start()])]
    total = len(calls)
    if total != len(names):
        sys.exit("check_screens_fresh FAILED: %d emit() call(s) in uirender.c but only %d with a "
                 "STRING LITERAL. This gate derives its list by reading those literals, so an "
                 "emit(variable) is a screen it cannot see — generated, committed, and checked by "
                 "nothing. Spell the name out at the call site." % (total, len(names)))
    return names

SCREENS = screens()

def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)

# WHERE A SCREEN COUNTS AS SHOWN: the pages a reader goes to — the README (the front door) and every page under docs/
# (the user, developer and bench guides). Note: THE RULE IS "SOMEWHERE A READER GOES", NOT "ANY FILE THAT MENTIONS IT":
# a private research note is not a reader page, a filename mentioned in prose or in a code block is not a picture, and
# widening this until it always passes is how the check dies.
def is_reader_page(rel):
    rel = rel.replace(os.sep, "/")
    return rel == "README.md" or (rel.startswith("docs/") and rel.endswith(".md"))


def reader_pages(root=ROOT):
    """{relpath: text} of every reader page that exists under `root`."""
    rels = ["README.md"] + [os.path.relpath(p, root) for p in
                            glob.glob(os.path.join(root, "docs", "**", "*.md"), recursive=True)]
    return {r: open(os.path.join(root, r), encoding="utf-8", errors="replace").read()
            for r in sorted(set(rels)) if os.path.isfile(os.path.join(root, r))}


# An image EMBED: markdown ![alt](target) or HTML <img src="target">. A link [text](x.png) is not a picture.
EMBED = re.compile(r'!\[[^\]]*\]\(\s*<?([^)\s>]+)|<img\b[^>]*?\bsrc\s*=\s*["\']([^"\']+)["\']', re.I)
NOT_RENDERED = re.compile(r"<!--.*?-->|^ {0,3}(```|~~~).*?^ {0,3}\1[^\n]*$", re.S | re.M)


def shown(text):
    """The screen names a page SHOWS: embeds of a .png in assets/screens/, outside comments and code fences."""
    out = set()
    for m in EMBED.finditer(NOT_RENDERED.sub("", text)):
        tgt = (m.group(1) or m.group(2)).split("#")[0].split("?")[0].replace("\\", "/")
        if tgt.endswith(".png") and "assets/screens/" in tgt:
            out.add(tgt.rsplit("/", 1)[-1][:-4])
    return out


def unshown(screens, pages):
    """The screens (names) that NO reader page in `pages` ({relpath: text}) shows. Pure, so the selftest can call it."""
    seen = set()
    for rel, txt in pages.items():
        if is_reader_page(rel):
            seen |= shown(txt)
    return [n for n in screens if n not in seen]


def check_referenced():
    """Every screen the renderer emits must actually APPEAR on a page a reader will see.

    Note: THE FRESHNESS CHECK PROVES A PICTURE MATCHES THE CODE. It says nothing about whether anyone can SEE it: a
    screenshot generated, byte-compared and committed but shown on no page is work that silently did not land.

    The reverse direction is deliberately NOT checked here: a page may show images that are not generated screens (the
    logo, diagrams), and forbidding that would be a rule about prose. Whether every image a page shows EXISTS is
    check_doc_links.py's job.
    """
    pages = reader_pages()
    if not pages:
        return ["no reader page exists (README.md, docs/**/*.md)"]
    return ["%s.png is generated but shown on NO reader page (README.md or docs/**/*.md) — embed it where a reader "
            "will see it, or drop the scene from uirender.c if it is not worth showing" % n
            for n in unshown(SCREENS, pages)]


def main():
    unref = check_referenced()
    if unref:
        print("check_screens_fresh FAILED — a generated screen is shown to nobody:")
        for e in unref: print("   " + e)
        return 1
    tmp = tempfile.mkdtemp(prefix="screens_")
    exe = os.path.join(tmp, "uirender")

    r = run(["gcc", "-DLCD_HOST", "-I.", *["-I" + d for d in fwsrc.incdirs()], "-O2", "-std=c11", fwsrc.path("uirender.c"), "-o", exe],
            cwd=MON)
    if r.returncode:
        print("FAIL: uirender.c does not build\n" + r.stderr[:2000]); return 1

    env = dict(os.environ, OUTDIR=tmp)
    r = run([exe], cwd=MON, env=env)
    if r.returncode:
        # the renderer's own assertion: a pixel outside its addressed window
        print("FAIL: uirender reported a problem\n" + r.stdout[-1500:]); return 1

    bad = []
    for s in SCREENS:
        ppm = os.path.join(tmp, s + ".ppm")
        png = os.path.join(tmp, s + ".png")
        c = run([sys.executable, os.path.join(HERE, "ppm2png.py"), ppm, png, "3"])
        if c.returncode:
            print("FAIL: ppm2png failed for %s\n%s" % (s, c.stderr[:500])); return 1
        ref = os.path.join(OUT, s + ".png")
        if not os.path.exists(ref):
            bad.append("%s.png is MISSING from assets/screens/" % s)
        elif not filecmp.cmp(png, ref, shallow=False):
            bad.append("%s.png does NOT match what the firmware now draws" % s)

    if bad:
        for b in bad: print("FAIL: " + b)
        print("check_screens_fresh: %d FAILURE(S) — run `make screens` and commit the result." % len(bad))
        return 1
    print("check_screens_fresh: PASS (%d screens, each shown on a reader page) — the documentation's pictures match "
          "the code" % len(SCREENS))
    return 0



def selftest_pages():
    """The SHOWN-ON-A-READER-PAGE rule, called directly with synthetic pages: which files count, and what counts as shown."""
    import io, contextlib
    E = "<img src=\"../../assets/screens/%s.png\" width=\"320\">"
    M = "![x](assets/screens/%s.png)"
    cases = [
        # (name, pages, want_unshown)
        ("shown only on a docs/user page (an <img> embed)", {"docs/user/a.md": E % "s"}, []),
        ("shown only on the README (a markdown embed)", {"README.md": M % "s"}, []),
        ("shown only on a nested docs page", {"docs/developer/protocols/p.md": E % "s"}, []),
        ("shown on NO page", {"README.md": M % "other", "docs/user/a.md": "text"}, ["s"]),
        ("shown only in a private research note", {private_ref.PRIVATE_DIR + "/docs/n.md": E % "s"}, ["s"]),
        ("shown only on a page outside docs/", {"firmware/monitor/README.md": M % "s"}, ["s"]),
        ("only NAMED in prose, not embedded", {"docs/user/a.md": "see s.png and `assets/screens/s.png`"}, ["s"]),
        ("only LINKED, not embedded", {"docs/user/a.md": "[the screen](../../assets/screens/s.png)"}, ["s"]),
        ("only inside a code fence", {"docs/user/a.md": "```\n" + (M % "s") + "\n```\n"}, ["s"]),
        ("only inside an HTML comment", {"docs/user/a.md": "<!-- " + (E % "s") + " -->"}, ["s"]),
        ("only a LONGER name containing it (s_tx.png)", {"docs/user/a.md": E % "s_tx"}, ["s"]),
        ("a same-named png outside assets/screens/", {"docs/user/a.md": "![x](../img/s.png)"}, ["s"]),
    ]
    bad = 0
    for name, pages, want in cases:
        with contextlib.redirect_stdout(io.StringIO()):
            got = unshown(["s"], pages)
        ok = (got == want)
        print("  %-54s -> %s" % (name, ("correct (%s)" % ("fails" if want else "passes")) if ok
                                 else "*** WRONG: unshown=%s, wanted %s ***" % (got, want)))
        bad += 0 if ok else 1
    return bad


def selftest():
    """Fault injection: the whole gate through the shared gateproof harness, the reader-page rule directly."""
    import gateproof
    bad = gateproof.prove(__file__, [
        # The whole point of the gate: the screenshots are rendered by the firmware's OWN draw code, so a UI change that
        # is not re-rendered leaves the documentation showing a radio that no longer exists. Any visible change to a
        # painted screen must fail until `make screens` is re-run.
        # The unshown-screen class: a new scene added to the renderer and shown to nobody.
        ("a NEW scene that is shown nowhere", "uirender.c",
         '    emit("splash");', '    emit("splash");\n    emit("never_shown");'),
        ("a screen renamed away from every page that shows it", "uirender.c",
         '    emit("bootlog");', '    emit("bootlog_renamed");'),
        # A docs page is a real home: dropping the ONLY embed of a screen (pair_fail is shown on the pairing page only)
        # must fail, and dropping the README's embed of a screen a docs page also shows must not.
        ("the only page showing a screen drops it", "../../docs/user/pairing.md",
         '<img src="../../assets/screens/pair_fail.png"', '<img src="../../assets/screens/pair_fail_gone.png"'),
        ("...the README drops a screen a docs page also shows", "../../README.md",
         "![Hop View](assets/screens/hop_view.png)", "Hop View", False),
        ("a UI string change that was never re-rendered", "uirender.c",
         'ui_boot_note("KEY HELD", "MENU", UI_HI);',
         'ui_boot_note("KEY HELD", "GREEN", UI_HI);'),
        # POSITIVE CONTROL: the comparison is on RENDERED PIXELS, not on source text. A comment change must not fail the
        # build and send someone to re-run `make screens` for nothing.
        ("...a comment-only edit in the render harness", "uirender.c",
         "ui_boot_note(\"KEY HELD\", \"MENU\", UI_HI);",
         "ui_boot_note(\"KEY HELD\", \"MENU\", UI_HI);  /* selftest */", False),
    ], timeout=300, verdict=False)
    print(" the reader-page rule, called directly:")
    bad += selftest_pages()
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

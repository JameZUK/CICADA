"""gateproof — one harness that proves a build gate by fault injection, for every gate.

Bespoke selftests per gate would be many copies of the same five steps — mirror the tree, mutate a file, run the gate,
assert it fires, assert the clean tree does not — and each copy is a place for the harness itself to be subtly wrong (a
broken selftest can go unnoticed for weeks). One harness serves them all.

THE TRICK THAT MAKES ONE HARNESS ENOUGH: every gate resolves the firmware directory from its OWN `__file__`. So instead
of parameterising each script, the gate is COPIED into a mirrored tree — <tmp>/tools/<gate>.py alongside
<tmp>/firmware/monitor/ — and run from there. It then reads the mutated copy believing it is the real one, and not a
line of any gate has to change.

WHAT EVERY PROOF ASSERTS, and the second half matters as much as the first:
  · the CLEAN mirrored tree passes — a gate that fires on correct code gets switched off;
  · each named mutation is CAUGHT — with the mutation's anchor checked first, so a gate whose
    injection has rotted says "anchor absent" (a real failure) instead of silently testing nothing.
"""
import contextlib, io, os, re, shutil, subprocess, sys, tempfile
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # the private directory's name lives there (a public tree has no such directory)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
MON = fwsrc.MON
# Read-only trees a gate may consult: SYMLINKED, never copied (re/ holds multi-MB stock images).
# A SYMLINKED TREE CAN NEVER BE A MUTATION TARGET — a write through it lands in the REAL repo: a positive control naming
# ../blink/gd32f303_app.ld, resolved through a blink symlink, would edit and restore the LIVE linker script on every
# run, and an interrupted run would leave the real tree mutated. A build gate must not be able to touch the tree it is
# judging. So blink/ is in COPY_DIRS below (the linker script IS part of the flash-map invariant), and _mutation_path()
# refuses ANY path that escapes the mirror.
# THE MIRROR IS COMPLETE BY CONSTRUCTION, NOT BY LIST. Everything under the repo root and under the two nested parents
# is reachable: what a gate may MUTATE is COPIED, and every other directory is SYMLINKED so it is readable but (per the
# escape guard below) unwritable. A hand-kept list misses the next place a gate reads (a capture tree, say), and the
# failure mode of that omission is a proof that silently tests less than it claims — or, caught by "clean tree already
# fails", a gate that reads as broken.
# docs/ is copied because the documentation gates (check_screens_fresh, check_recipe_refs) are proven by mutating a page.
COPY_DIRS = [("firmware", "blink"), ("crypto-core",), ("bench",), ("docs",),
             (private_ref.PRIVATE_DIR, "docs")]
PARENTS = [(), (private_ref.PRIVATE_DIR,), ("firmware",)]


def _copytree_present(src, dst, copy_function=shutil.copy2):
    """shutil.copytree, except that an entry DELETED after copytree listed it is skipped instead of failing the mirror.
    Under the parallel `make -k` other targets create and remove scratch files in the very trees mirrored here
    (crypto-core's fault-inject loops write test_<x>_fi and its .log, then rm them): copytree listed one, it vanished,
    and an unrelated gate's proof FAILED with "No such file" (2026-12-15, check_bandplan_wire, on
    crypto-core/test_timesync_fi.log). A file that vanishes mid-build is a build artefact, never a tracked source. Every
    other error - a source that still exists but could not be copied, a destination that could not be written - still
    raises. `copy_function` is only for the selftest, which deletes a file at the moment copytree reaches it."""
    try:
        shutil.copytree(src, dst, copy_function=copy_function)
    except shutil.Error as e:
        real = [x for x in e.args[0] if not (isinstance(x, tuple) and len(x) == 3 and not os.path.lexists(x[0]))]
        if real:
            raise shutil.Error(real)


def _mirror(gate_path):
    """A temp tree the gate will believe is the repo. Returns (tmpdir, gate_copy_path, mon_copy)."""
    d = tempfile.mkdtemp(prefix="gateproof_")
    tools = os.path.join(d, "tools")
    os.makedirs(tools)
    # the gate, plus every sibling it might import or read (legends, helper modules)
    for f in os.listdir(HERE):
        if f.endswith((".py", ".json")):
            shutil.copy(os.path.join(HERE, f), tools)
    mon = os.path.join(d, "firmware", "monitor")
    os.makedirs(os.path.dirname(mon), exist_ok=True)
    _copytree_present(MON, mon)
    for parts in COPY_DIRS:
        src, dst = os.path.join(ROOT, *parts), os.path.join(d, *parts)
        if os.path.isdir(src) and not os.path.exists(dst):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            _copytree_present(src, dst)
    # link everything else that exists at each parent level, and copy the root-level files (README.md
    # is itself a mutation target — check_readme_fresh reads it).
    for parts in PARENTS:
        base = os.path.join(ROOT, *parts)
        if not os.path.isdir(base):
            continue
        os.makedirs(os.path.join(d, *parts), exist_ok=True)
        for name in os.listdir(base):
            if name.startswith(".") or name == "__pycache__":
                continue
            src, dst = os.path.join(base, name), os.path.join(d, *parts, name)
            if os.path.exists(dst):
                continue
            if os.path.isdir(src):
                try:
                    os.symlink(src, dst)
                except OSError:
                    pass
            elif not parts:
                shutil.copy(src, dst)
    return d, os.path.join(tools, os.path.basename(gate_path)), mon


_RC_TIMEOUT, _RC_CRASH = 99, 98
def _run(gate_copy, timeout=180):
    """The mutated gate's verdict: 0 = passed, other = FAILED (caught). A gate that CRASHED (a Python traceback) or HUNG
    did not judge anything — counting either as "caught" would let a mutant that broke the gate's own parser read as a
    fault the gate detects. Both are reported as _RC_CRASH / _RC_TIMEOUT so prove() can say so."""
    try:
        r = subprocess.run([sys.executable, gate_copy], capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return _RC_TIMEOUT
    if r.returncode != 0 and b"Traceback (most recent call last)" in (r.stderr or b""):
        return _RC_CRASH
    return r.returncode


def prove(gate_path, cases, timeout=180, verdict=True):
    """cases = [(name, relpath_under_monitor_or_repo, old_text, new_text)].

    `old_text` of None means APPEND `new_text` — an injection with no anchor to rot (check_wdt_raw's). `relpath` is
    resolved under firmware/monitor first (BY NAME, through fwsrc, so a bare unit name finds its src/<subsystem>/
    folder), then the repo root, so a gate that reads README.md or a recipe can be proven the same way.

    `old_text` may also be a LIST of strings, with `new_text` a list of the same length: the edits are
    applied pairwise, as ONE mutation. Some defects cannot be expressed as a single edit — renaming a
    function away has to touch its declaration, its definition and its call sites, and a probe that
    changes only one of them leaves the token in the file and proves nothing.

    A CASE MAY CARRY A FIFTH ELEMENT, `expect=False`, meaning the mutation must NOT fire. Those POSITIVE CONTROLS are
    half the value: a gate that catches its defect but also flags legitimate code is the failure mode that gets gates
    switched off. check_hop_slot is the example — an unmarked use of HOP_SLOT_SECONDS must fire, the same use carrying
    its `hop-slot-exempt:` marker must not.
    """
    d, gate_copy, mon = _mirror(gate_path)
    bad = 0
    try:
        if _run(gate_copy, timeout) != 0:
            print("  %-54s -> *** FALSE POSITIVE (clean tree already fails) ***" % "unmutated mirror")
            return 1
        print("  %-54s -> clean" % "unmutated mirror")

        for case in cases:
            name, rel, old, new = case[:4]
            expect = case[4] if len(case) > 4 else True
            p = fwsrc.path(rel, mon)        # a unit BY NAME, in whichever src/ folder the mirror holds it
            if not os.path.exists(p):
                p = os.path.join(d, rel)
            if not os.path.exists(p):
                print("  %-54s -> SELFTEST BROKEN: %s not in the mirror" % (name, rel)); bad += 1
                continue
            # the mutation must land INSIDE the mirror. realpath resolves symlinks, so a rel that
            # walks out through a LINK_DIRS tree (or any ../) is caught here rather than editing the
            # real repo. Failing loudly beats a proof that quietly rewrites what it is proving.
            if os.path.commonpath([os.path.realpath(p), os.path.realpath(d)]) != os.path.realpath(d):
                print("  %-54s -> SELFTEST BROKEN: %s escapes the mirror (resolves to %s) — refusing "
                      "to mutate the real tree" % (name, rel, os.path.realpath(p))); bad += 1
                continue
            orig = open(p, encoding="utf-8", errors="replace").read()
            if old is None:
                mutated = orig + new
            elif isinstance(old, (list, tuple)):
                if len(old) != len(new):
                    print("  %-54s -> SELFTEST BROKEN: %d anchors, %d replacements"
                          % (name, len(old), len(new))); bad += 1
                    continue
                mutated, miss = orig, [o for o in old if o not in orig]
                if miss:
                    print("  %-54s -> SELFTEST BROKEN: %d of %d anchors absent in %s"
                          % (name, len(miss), len(old), rel)); bad += 1
                    continue
                for o, n in zip(old, new):
                    mutated = mutated.replace(o, n, 1)
            else:
                if old not in orig:
                    print("  %-54s -> SELFTEST BROKEN: anchor absent in %s" % (name, rel)); bad += 1
                    continue
                mutated = orig.replace(old, new, 1)
            open(p, "w", encoding="utf-8").write(mutated)
            rc = _run(gate_copy, timeout)
            open(p, "w", encoding="utf-8").write(orig)
            if rc in (_RC_TIMEOUT, _RC_CRASH):   # neither caught nor allowed: the gate itself broke
                print("  %-54s -> SELFTEST BROKEN: the gate %s on this mutant instead of judging it"
                      % (name, "TIMED OUT" if rc == _RC_TIMEOUT else "CRASHED (traceback)")); bad += 1
                continue
            hit = rc != 0
            if expect:
                print("  %-54s -> %s" % (name, "caught" if hit else "*** NOT CAUGHT ***"))
                bad += 0 if hit else 1
            else:
                print("  %-54s -> %s" % (name, "*** FALSE POSITIVE ***" if hit else "correctly allowed"))
                bad += 1 if hit else 0
    finally:
        shutil.rmtree(d, ignore_errors=True)
    # `verdict=False` for a selftest that is only PART of a gate's proof and prints its own verdict
    # at the end — check_readme_fresh proves its stamp half here and its drift half directly, and
    # two "SELFTEST PASSED" lines in one run read as two separate results.
    if verdict:
        print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


# ── Code-anchored mutants ─────────────────────────────────────────────────────────────────────────────────────────
# A fault injection anchored on COMMENT text rots as soon as the comment is reworded, and it ties the comment's wording to
# a gate. These helpers anchor on CODE instead: the match runs on a copy of the file whose comments are blanked to spaces
# (same length, same lines), so it can only land on code, and it may pick the nth match or search inside one function.
# A case is then (name, rel, fw(rel), code_mutant(fw(rel), ...)): the whole file is the anchor, the mutant its replacement.

def fw(rel):
    """A firmware file's text, found BY NAME (as prove() resolves `rel`)."""
    return open(fwsrc.path(rel), encoding="utf-8", errors="replace").read()


def blank_comments(src):
    """`src` with every C comment replaced by spaces (newlines kept) and string / char literals untouched: the same length
    and layout, so a match found in it addresses the same span of `src`."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c in "\"'":
            j = i + 1
            while j < n and src[j] != c and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1]); i = j + 1
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in src[i:j])); i = j
        elif src.startswith("//", i):
            j = src.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        else:
            out.append(c); i += 1
    return "".join(out)


def fn_span(src, sig_rx):
    """(start, end) of the function whose signature matches `sig_rx` (searched in code only), through its closing brace."""
    blank = blank_comments(src)
    i = None
    for m in re.finditer(sig_rx, blank):          # the DEFINITION: the first match followed by `{` before any `;`
        k = m.end() - 1 if blank[m.end() - 1] == "{" else m.end()
        semi, brace = blank.find(";", k), blank.find("{", k)
        if brace >= 0 and (semi < 0 or brace < semi):
            i = brace
            break
    assert i is not None, "SELFTEST BROKEN: no function definition matches %r" % sig_rx
    depth = 0
    for k in range(i, len(blank)):
        depth += blank[k] == "{"
        depth -= blank[k] == "}"
        if depth == 0:
            return m.start(), k + 1
    raise AssertionError("SELFTEST BROKEN: unbalanced braces after %r" % sig_rx)


def code_mutant(text, rx, repl, nth=0, scope=None, flags=0):
    """`text` with the nth match of `rx` in its CODE (comments blanked; inside the function matching `scope` when given)
    replaced by `repl` (an re template). When `rx` has a group named `x`, only that group is replaced and the rest of the
    match is context, which may run across a comment (e.g. `(?P<x>lock_call) next_statement`). The replaced span may not cut
    through a comment, and an absent anchor raises AssertionError("SELFTEST BROKEN: ..."), so a rotted injection fails
    loudly instead of testing nothing."""
    blank = blank_comments(text)
    lo, hi = fn_span(text, scope) if scope else (0, len(text))
    ms = list(re.finditer(rx, blank[lo:hi], flags))
    assert len(ms) > nth, "SELFTEST BROKEN: %r matches %d time(s) in the code%s (wanted match #%d)" % (
        rx, len(ms), " of %r" % scope if scope else "", nth + 1)
    m = ms[nth]
    g = "x" if "x" in m.re.groupindex else 0
    s, e = lo + m.start(g), lo + m.end(g)
    assert text[s:e] == blank[s:e], "SELFTEST BROKEN: %r would cut through a comment" % rx
    return text[:s] + m.expand(repl) + text[e:]


def _selftest():
    """The mirror's own proof (wired into `make gateselftests`): a file deleted mid-copy is skipped, a real copy error
    still raises, and the OLD rule (plain copytree) fails on the same vanish - so this test reproduces the field failure
    rather than passing on a case that never fired."""
    fails = []
    with tempfile.TemporaryDirectory(prefix="gateproof_selftest_") as t:
        def tree():
            src = tempfile.mkdtemp(dir=t)
            os.makedirs(os.path.join(src, "sub"))
            for n in ("keep.c", "gone.log", os.path.join("sub", "bad.c")):
                with open(os.path.join(src, n), "w") as f:
                    f.write(n)
            return src
        def vanish(s, d):                 # another target removes its scratch file as copytree reaches it
            if os.path.basename(s) == "gone.log":
                os.remove(s)
            return shutil.copy2(s, d)
        def unreadable(s, d):             # a source that still exists but cannot be copied
            if os.path.basename(s) == "bad.c":
                raise PermissionError(13, "Permission denied", str(s))
            return shutil.copy2(s, d)
        src, dst = tree(), os.path.join(t, "m1")
        try:
            _copytree_present(src, dst, copy_function=vanish)
            if not os.path.isfile(os.path.join(dst, "keep.c")) or not os.path.isfile(os.path.join(dst, "sub", "bad.c")):
                fails.append("a file deleted mid-copy: the rest of the tree was not copied")
            if os.path.exists(os.path.join(dst, "gone.log")):
                fails.append("a file deleted mid-copy appears in the mirror")
        except Exception as e:
            fails.append("a file deleted mid-copy failed the mirror: %r" % (e,))
        src, dst = tree(), os.path.join(t, "m2")
        try:
            _copytree_present(src, dst, copy_function=unreadable)
            fails.append("a source that still exists but could not be copied was skipped silently")
        except shutil.Error:
            pass
        src, dst = tree(), os.path.join(t, "m3")
        try:
            shutil.copytree(src, dst, copy_function=vanish)
            fails.append("the old rule (plain copytree) passed the vanish: this test no longer reproduces the field failure")
        except shutil.Error:
            pass
    for f in fails:
        print("FAIL gateproof --selftest: " + f)
    if not fails:
        print("gateproof --selftest: ok (a file deleted mid-copy is skipped; a real copy error raises; plain copytree fails the same case)")
    return 1 if fails else 0


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())

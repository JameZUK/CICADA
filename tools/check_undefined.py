#!/usr/bin/env python3
"""check_undefined.py — catch names a module uses but may not have bound, WITHOUT running it.

A tool that calls struct.unpack_from() with no `import struct` parses fine, imports fine, and dies on the bench mid-run
— a bench cycle burned on a one-word omission. A check that injects `struct` into an exec namespace PASSES on code that
cannot work: a test that does not exercise the real import path proves nothing. A recurring failure gets tooling, not
another local fix.

HOW. Compile the module (no execution, so no side effects and no hardware), walk every nested code
object, and collect the operand of every LOAD_GLOBAL. Those are exactly the names resolved against
module globals plus builtins at runtime. Anything not bound at module scope and not a builtin will
raise NameError the first time that line runs. Using LOAD_GLOBAL specifically — rather than co_names —
avoids the false positives from attribute access.

Deliberately NOT a general linter: it answers one question, the one that has actually cost time.

  python3 check_undefined.py FILE...        # exits non-zero if anything is unresolvable
"""
import ast, builtins, dis, os, shutil, sys, types


def _module_nodes(tree):
    """every node at MODULE scope: reachable without entering a def / lambda / class body (their NAMES still bind)."""
    stack = list(ast.iter_child_nodes(tree))
    while stack:
        n = stack.pop()
        yield n
        if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef, ast.Lambda)):
            continue
        stack.extend(ast.iter_child_nodes(n))


def module_bindings(tree):
    """Every name bound at MODULE scope: imports, defs, classes, assignments, for/with targets, except handlers — in the
    module's own statements (and their if/try/for/with blocks) — plus every name a function declares `global`.
    Not every function body (ast.walk): that would count any function's LOCAL as module-level, and a function reading
    a name bound only inside ANOTHER function would pass — a NameError on the bench."""
    out = set(dir(builtins)) | {"__file__", "__name__", "__doc__", "__builtins__"}
    for node in ast.walk(tree):                     # a `global x` in a function binds a module name wherever it sits
        if isinstance(node, ast.Global):
            out.update(node.names)
    for node in _module_nodes(tree):
        if isinstance(node, ast.Import):
            for a in node.names:
                out.add((a.asname or a.name).split(".")[0])
        elif isinstance(node, ast.ImportFrom):
            for a in node.names:
                out.add(a.asname or a.name)
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            out.add(node.name)
        elif isinstance(node, ast.Global):
            out.update(node.names)
        elif isinstance(node, (ast.Assign, ast.AugAssign, ast.AnnAssign, ast.For, ast.AsyncFor,
                               ast.With, ast.AsyncWith, ast.NamedExpr)):
            # any Name in a store position anywhere in the statement
            for n in ast.walk(node):
                if isinstance(n, ast.Name) and isinstance(n.ctx, ast.Store):
                    out.add(n.id)
                elif isinstance(n, ast.alias):
                    out.add((n.asname or n.name).split(".")[0])
        elif isinstance(node, (ast.Try,)):
            for h in node.handlers:
                if h.name:
                    out.add(h.name)
    return out


def _binding_linenos(node, name):
    """Every line inside `node` that BINDS `name` — all the forms, not just `x = ...`.

    Note: NOT ONLY `ast.Name` IN A STORE CONTEXT. A nested `def _i(...)` is an `ast.FunctionDef`: it binds the name and
    emits no Store Name node at all, so a Store-only scan finds ZERO bindings, falls into the `loads and not stores`
    arm, and returns True unconditionally — the verdict for every nested helper is then decided by whether CPython
    happens to emit LOAD_FAST_CHECK (an optimiser heuristic, not a property of the code: a function crossing 77 -> 78
    locals on an unrelated edit trips it). Imports inside a function and `except ... as e` are invisible the same way.
    (`for` targets and `with ... as` DO produce Store Names.)
    A parameter or a global/nonlocal declaration is bound before the body runs, so it reports line 0 —
    earlier than any possible read.
    """
    out = []
    # A COMPREHENSION BINDS ITS TARGETS BEFORE ITS ELEMENT RUNS, whatever the source order. In `[f(i)\n for i in xs]`
    #   the read of `i` is on the line ABOVE its `for`, so a pure line-order test calls it "read before bound" —
    #   surfacing only when CPython (3.12+, comprehensions inlined into the function, PEP 709) emits LOAD_FAST_CHECK for
    #   it. Every target of every generator is therefore bound AT THE COMPREHENSION'S FIRST LINE (the walrus inside one
    #   still binds where it is written).
    comp_lines = {}
    for n in ast.walk(node):
        if isinstance(n, (ast.ListComp, ast.SetComp, ast.DictComp, ast.GeneratorExp)):
            for g in n.generators:
                for t in ast.walk(g.target):
                    if isinstance(t, ast.Name):
                        comp_lines[id(t)] = n.lineno
    for n in ast.walk(node):
        if isinstance(n, ast.Name) and n.id == name and isinstance(n.ctx, ast.Store):
            out.append(comp_lines.get(id(n), n.lineno))
        elif isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)) and n.name == name:
            out.append(n.lineno)
        elif isinstance(n, ast.alias) and (n.asname or n.name).split(".")[0] == name:
            out.append(getattr(n, "lineno", 0))
        elif isinstance(n, ast.ExceptHandler) and n.name == name:
            out.append(n.lineno)
        elif isinstance(n, (ast.MatchAs, ast.MatchStar)) and n.name == name:
            out.append(n.lineno)
        elif isinstance(n, ast.arg) and n.arg == name:
            out.append(0)
        elif isinstance(n, (ast.Global, ast.Nonlocal)) and name in n.names:
            out.append(0)
    return out


def _used_before_assigned(tree, code, name):
    """Is this local READ, in source order, before it is ever BOUND in the same function?

    CPython emits LOAD_FAST_CHECK whenever it cannot prove a local is bound, and in assert-heavy or
    branchy code that is often conservative rather than wrong — flagging those as errors would make
    the tool noise, and a noisy checker gets ignored, which is how the bug it exists to catch gets
    through. The fatal case is specific and easy to separate: the first READ appears BEFORE the first
    WRITE. That is exactly `prev_tick`, read at line 221 with its initialiser at 228, which crashed on
    the bench with UnboundLocalError and streamed 0 records.
    Conditional binding (assigned only inside a loop or an `if`) is real but a different, weaker class,
    so it is reported by --all rather than failing the check.
    """
    for node in ast.walk(tree):
        if not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            continue
        if node.name != code.co_name:
            continue
        loads = [n.lineno for n in ast.walk(node)
                 if isinstance(n, ast.Name) and n.id == name and isinstance(n.ctx, ast.Load)]
        stores = _binding_linenos(node, name)
        if loads and stores:
            return min(loads) < min(stores)
        if loads and not stores:
            return True
    return False


def codes(c, acc):
    for k in c.co_consts:
        if isinstance(k, types.CodeType):
            acc.append(k)
            codes(k, acc)
    return acc


def check(path):
    src = open(path).read()
    tree = ast.parse(src)
    bound = module_bindings(tree)
    bad = {}
    for c in codes(compile(src, path, "exec"), []):
        for ins in dis.get_instructions(c):
            if ins.opname == "LOAD_GLOBAL":
                nm = ins.argval
                if isinstance(nm, str) and nm not in bound:
                    bad.setdefault(nm, set()).add(c.co_name)
            elif ins.opname == "LOAD_FAST_CHECK" and _used_before_assigned(tree, c, ins.argval):
                # Note: POSSIBLY-UNBOUND LOCAL. CPython emits LOAD_FAST_CHECK instead of LOAD_FAST exactly when it
                # cannot prove the local is bound on every path — a local read before its initialiser exists, which the
                # LOAD_GLOBAL scan above cannot see (it fails on the bench with UnboundLocalError).
                bad.setdefault("%s (local, may be unbound)" % ins.argval, set()).add(c.co_name)
    return bad


def main(argv):
    rc = 0
    for p in argv:
        bad = check(p)
        if bad:
            rc = 1
            print("%s:" % p)
            for nm, where in sorted(bad.items()):
                print("   ⛔ '%s' is used in %s but never defined or imported"
                      % (nm, ", ".join(sorted(where))))
        else:
            print("%s: ok" % p)
    return rc




def selftest():
    """Fault injection, DIRECT — this gate takes file arguments, so a mirrored bare run proves nothing.

    Note: WHY NOT gateproof: every other gate reads a fixed set of files and can be proven by mutating
    the mirrored tree underneath it. check_undefined is handed its targets on the command line (the
    Makefile passes the recipes, benchctl and benchlib), so running the mirrored copy with NO
    arguments checks nothing and exits 0 — a mutation aimed at it could never fire, and the gate
    would look proven while testing nothing. Its checker is a pure function of one file, so
    it is exercised directly instead.

    The first case is the motivating defect: a call to struct.unpack_from() with no `import struct`. It parses, it
    imports, and it dies on the bench mid-run.
    """
    import tempfile, textwrap
    CASES = [
        ("a name used with no import (the iorate.py defect)", True, """
            def go(b):
                return struct.unpack_from("<I", b, 0)
        """),
        # THE HOLE: a name bound only as ANOTHER function's local must not count as module-level (a deleted assignment
        #   in one function, hidden by a third function's own local of the same name).
        ("a name bound only as ANOTHER function's local (the vbert rxd slip)", True, """
            def builds():
                rxd = {}
                return rxd
            def reads():
                return rxd
        """),
        ("...a name a function declares global and binds (a real module name)", False, """
            def setup():
                global CACHE
                CACHE = {}
            def use():
                return CACHE
        """),
        ("a name used only inside a nested function", True, """
            def outer():
                def inner(b):
                    return json.loads(b)
                return inner
        """),
        # POSITIVE CONTROLS. Each is a way a name can legitimately be bound; a gate that flagged
        #   any of them would be switched off within a day, and three of these shapes are all over
        #   the recipes.
        ("...the same call WITH the import", False, """
            import struct
            def go(b):
                return struct.unpack_from("<I", b, 0)
        """),
        ("...a name bound by a function argument", False, """
            def go(struct, b):
                return struct.unpack_from("<I", b, 0)
        """),
        ("...a name bound by a for-loop target", False, """
            def go(rows):
                for struct in rows:
                    print(struct)
        """),
        ("...a name bound by a with-statement alias", False, """
            def go(p):
                with open(p) as fh:
                    return fh.read()
        """),
        ("...a builtin", False, """
            def go(xs):
                return sorted(len(x) for x in xs)
        """),
        # THE LOAD_FAST_CHECK ARM, END TO END. `helper` is read on the `if flag` path
        #   before its `def` executes, so this really does raise UnboundLocalError and CPython really
        #   does emit LOAD_FAST_CHECK — verified, not assumed. Without a case of this shape the whole
        #   possibly-unbound-local arm would be exercised by nothing.
        ("a nested helper READ on a path that skips its def", True, """
            def go(flag):
                if flag:
                    return helper()
                def helper():
                    return 1
                return helper()
        """),
    ]
    d = tempfile.mkdtemp(prefix="undefcheck_")
    bad = 0
    try:
        for name, expect, body in CASES:
            p = os.path.join(d, "zz_case.py")
            open(p, "w").write(textwrap.dedent(body).lstrip())
            hit = bool(check(p))
            if expect:
                print("  %-54s -> %s" % (name, "caught" if hit else "*** NOT CAUGHT ***"))
                bad += 0 if hit else 1
            else:
                print("  %-54s -> %s" % (name, "*** FALSE POSITIVE ***" if hit else "correctly allowed"))
                bad += 1 if hit else 0
    finally:
        shutil.rmtree(d, ignore_errors=True)

    # BINDING FORMS, DRIVEN DIRECTLY AT `_used_before_assigned`.
    # Note: THESE CANNOT GO THROUGH check(): a small synthetic function is one CPython can always prove bound, so it
    #   emits LOAD_FAST_BORROW and `_used_before_assigned` is never reached — the case would pass while testing nothing
    #   (a test that cannot produce the failure is not evidence of its absence; a real function reaches it only past
    #   CPython's local-count threshold). `_used_before_assigned` is a pure function of (tree, code-name, name), so it
    #   is called on its own here.
    BIND = [
        # name      expect_flag  source
        ("_i",  False, "def run():\n    def _i(p):\n        return p\n    return _i(1)\n"),
        ("_i",  True,  "def run():\n    x = _i(1)\n    def _i(p):\n        return p\n    return x\n"),
        ("json", False, "def run(b):\n    import json\n    return json.loads(b)\n"),
        ("e",   False, "def run():\n    try:\n        pass\n    except OSError as e:\n        return e\n"),
        ("arg", False, "def run(arg):\n    return arg\n"),
        ("prev_tick", True, "def run(xs):\n    d = prev_tick\n    prev_tick = xs\n    return d\n"),
        # a comprehension whose `for` is on a later line than its element is bound
        ("i",   False, "def run(rs):\n    odd = [i + 1\n           for i, r in enumerate(rs)]\n    return odd\n"),
        ("i",   False, "def run(rs):\n    return {i: r\n            for i, r in enumerate(rs)}\n"),
        # ...but a read BEFORE the comprehension (its target is not bound out there) is still caught
        ("i",   True,  "def run(rs):\n    x = i\n    odd = [i\n           for i in rs]\n    return x, odd\n"),
    ]

    class _C:
        pass

    for nm, expect, body in BIND:
        code = _C()
        code.co_name = "run"
        got = _used_before_assigned(ast.parse(body), code, nm)
        label = "_used_before_assigned(%r) in %s" % (nm, body.split("\n")[0])
        if got == expect:
            print("  %-54s -> %s" % (label, "flagged" if got else "correctly allowed"))
        else:
            print("  %-54s -> %s" % (label, "*** FALSE POSITIVE ***" if got else "*** NOT CAUGHT ***"))
            bad += 1

    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main(sys.argv[1:]))

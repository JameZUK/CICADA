#!/usr/bin/env python3
"""check_recipe_arity — a helper's return arity and its unpacking call sites must agree.

A helper that gains a return value breaks every call site that unpacks the old count, and a call site in a
rarely-taken branch is never executed, so nothing notices until it runs:

    ValueError: too many values to unpack (expected 2, got 3)

on the FIRST run of a recipe's `set=1` path — AFTER it has already written `rtc set` to BOTH radios. The clocks are
corrected and the recipe reports a traceback, which is the worst possible outcome: the operator cannot tell whether the
fix took, and the natural reading is "the correction failed". An untaken branch is untested code no matter how many
times the recipe as a whole has run ("check every consumer of anything you changed", R-P2).

Python cannot catch this: it is a runtime error, so `py_compile` and every import-time check pass
cleanly. Only execution or static analysis finds it, and execution is exactly what does not happen
for a rarely-taken branch on a bench that keys radios.

WHAT IT CHECKS. For every function whose return statements are ALL tuples of the SAME length N, every
tuple-unpacking assignment from a call to that function must unpack exactly N. Deliberately
conservative — it stays silent rather than guessing:
  · mixed arities across returns  -> the arity is not pinned, skip
  · any non-tuple / bare return   -> ditto (an error path returning None is legitimate)
  · starred targets (a, *b = f()) -> any arity is valid by construction, skip
  · a call whose result is NOT unpacked (x = f(), or f() alone) -> not an arity claim, skip
That conservatism is the point: a gate that fires on good code gets disabled, and then it protects
nothing.

Exit 0 clean, 1 on a mismatch. `--selftest` proves it catches the real defect and each allowance.
"""
import ast
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # the repository: tools/ and bench/ sit at its root
REPO = ROOT
SELF = os.path.abspath(__file__)


def _pinned_arities(tree):
    """name -> N for every function whose returns are all same-length tuples."""
    out = {}
    for node in ast.walk(tree):
        if not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            continue
        lens, ok = set(), True
        for sub in ast.walk(node):
            # a nested def's returns belong to IT, not to us
            if isinstance(sub, (ast.FunctionDef, ast.AsyncFunctionDef)) and sub is not node:
                continue
            if isinstance(sub, ast.Return):
                if sub.value is None or not isinstance(sub.value, ast.Tuple):
                    ok = False
                    break
                if any(isinstance(e, ast.Starred) for e in sub.value.elts):
                    ok = False
                    break
                lens.add(len(sub.value.elts))
        if ok and len(lens) == 1:
            out[node.name] = lens.pop()
    return out


def _called_name(call):
    f = call.func
    if isinstance(f, ast.Name):
        return f.id
    if isinstance(f, ast.Attribute):
        return f.attr
    return None


def scan(path):
    bad = []
    try:
        src = open(path, encoding="utf-8", errors="replace").read()
        tree = ast.parse(src)
    except Exception:
        return bad
    arity = _pinned_arities(tree)
    if not arity:
        return bad
    for node in ast.walk(tree):
        if not isinstance(node, ast.Assign) or not isinstance(node.value, ast.Call):
            continue
        name = _called_name(node.value)
        if name not in arity:
            continue
        for tgt in node.targets:
            if not isinstance(tgt, (ast.Tuple, ast.List)):
                continue                      # x = f() makes no arity claim
            if any(isinstance(e, ast.Starred) for e in tgt.elts):
                continue                      # a, *rest = f() is valid for any arity
            if len(tgt.elts) != arity[name]:
                bad.append((path, node.lineno, name, len(tgt.elts), arity[name]))
    return bad


def walk():
    bad = []
    for base in (os.path.join(ROOT, "bench"), os.path.join(ROOT, "tools")):
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d != "_archive" and not d.startswith(".")]
            for fn in filenames:
                if not fn.endswith(".py"):
                    continue
                p = os.path.join(dirpath, fn)
                if os.path.abspath(p) == SELF:
                    continue
                bad += scan(p)
    return bad


def selftest():
    import tempfile
    cases = [
        ("def _read(s):\n"
         "    if s: return (None, None, False)\n"
         "    return (1.0, 2.0, True)\n"
         "def run():\n"
         "    a, b = _read('x')\n", True, "THE REAL DEFECT: 3-tuple unpacked as 2"),
        ("def _read(s):\n"
         "    return (1.0, 2.0, True)\n"
         "def run():\n"
         "    a, b, c = _read('x')\n", False, "correct arity is CLEAN"),
        ("def _read(s):\n"
         "    return (1.0, 2.0, True)\n"
         "def run():\n"
         "    v = _read('x')\n", False, "not unpacked -> no arity claim, CLEAN"),
        ("def _read(s):\n"
         "    return (1.0, 2.0, True)\n"
         "def run():\n"
         "    a, *rest = _read('x')\n", False, "starred target -> any arity, CLEAN"),
        ("def _f(s):\n"
         "    if s: return (1, 2)\n"
         "    return (1, 2, 3)\n"
         "def run():\n"
         "    a, b = _f('x')\n", False, "MIXED arities -> not pinned, CLEAN (conservative)"),
        ("def _f(s):\n"
         "    if s: return None\n"
         "    return (1, 2, 3)\n"
         "def run():\n"
         "    a, b = _f('x')\n", False, "a bare None error path -> not pinned, CLEAN"),
        ("def _read(s):\n"
         "    return (1.0, 2.0, True)\n"
         "def run():\n"
         "    a, b, c, d = _read('x')\n", True, "too MANY targets also caught"),
    ]
    ok = 0
    for src, must_fail, label in cases:
        with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as f:
            f.write(src)
            p = f.name
        bad = scan(p)
        os.unlink(p)
        if bool(bad) == must_fail:
            ok += 1
        else:
            print("  SELFTEST FAIL: %s — expected %s, got %s"
                  % (label, "violation" if must_fail else "clean", bad or "clean"))
    print("check_recipe_arity selftest: %d/%d" % (ok, len(cases)))
    return 0 if ok == len(cases) else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = walk()
    if bad:
        print("check_recipe_arity: FAIL — %d unpacking site(s) disagree with the helper" % len(bad))
        for p, ln, name, got, want in sorted(bad):
            print("  %s:%d  %s() returns %d value(s), unpacked into %d"
                  % (os.path.relpath(p, REPO), ln, name, want, got))
        return 1
    print("check_recipe_arity: OK — every pinned helper's unpacking sites agree")
    return 0


if __name__ == "__main__":
    sys.exit(main())

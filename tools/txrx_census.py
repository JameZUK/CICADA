#!/usr/bin/env python3
"""txrx_census.py — enumerate the monitor's TX/RX paths and their SAFETY INTERLOCKS,
and fail if either regresses against a checked-in baseline.

WHY THIS EXISTS
---------------
TX and RX paths multiply silently (seven live DMR TX paths and ten RX paths at one count, three TX paths weeks
earlier), and nothing sees the growth unless something counts it.

Worse than the count is what it does to fixes: a correct fix lands in ONE path and the path actually exercised never
calls it (a faithful form only in `hw dmrfsm`, which the encrypted router never calls; a slot gate armed in one TX start
only, so the encrypted path ran with no gate at all) — when a fix is found, GREP WHICH PATHS REACH IT.

So this tool answers "which paths reach which interlock?" mechanically, from the LINKED IMAGE rather
than from source greps — reachability through the real call graph, including inlined/cloned bodies.
It then diffs against tools/txrx_paths.json and FAILS on:

  * a NEW path appearing that nobody declared      -> the count is growing again
  * a declared path VANISHING                      -> stale baseline, or a rename nobody recorded
  * a path LOSING an interlock it used to reach    -> the regression class above, caught mechanically

Note: WHAT IT DOES NOT DO. It does not judge whether a path *should* exist, and it does not merge
anything — merging TX paths is how the wire moves. It makes the population and its safety coverage
VISIBLE and enforced, which is the part that was missing.

Usage:  txrx_census.py <monitor.elf> [--update]     (--update rewrites the baseline, deliberately)
"""
import json, os, re, subprocess, sys

HERE     = os.path.dirname(os.path.abspath(__file__))
BASELINE = os.path.join(HERE, "txrx_paths.json")
OBJDUMP  = os.environ.get("CROSS", "arm-none-eabi-") + "objdump"
READELF  = os.environ.get("CROSS", "arm-none-eabi-") + "readelf"

# The interlocks that matter, and what each one actually guarantees.
INTERLOCKS = {
    "keydown_check":      "`rf keydown` PA-on guard — DEFAULTS to the interlock (opt-in, lower it deliberately)",
    "hw_tot_check":       "TOT (`hw tot`) — ships OFF; opt-in, and never past MP_PA_INTERLOCK_S",
    "io_abort_requested": "operator stop key (ESC/q/^C) + calls keydown_check itself",
}

def call_graph(elf):
    """name -> set(callees), from the linked image."""
    out = subprocess.run([OBJDUMP, "-d", elf], capture_output=True, text=True).stdout
    g, cur = {}, None
    fn = re.compile(r"^[0-9a-f]+ <([^>]+)>:")
    bl = re.compile(r"\bbl\s+[0-9a-f]+ <([^>+]+)")
    for line in out.split("\n"):
        m = fn.match(line)
        if m:
            cur = m.group(1); g.setdefault(cur, set()); continue
        if cur:
            m2 = bl.search(line)
            if m2:
                g[cur].add(m2.group(1))
    return g

def func_symbols(elf):
    """Names of symbols that are actually CODE (ELF type FUNC), or None if unobtainable.

    Note: WHY THIS FILTER EXISTS. gd32f303_app.ld merges .rodata into .text, so `objdump -d` happily disassembles CONST
    TABLES as if they were instructions and their symbols land in the call graph looking exactly like functions.
    ARM_TABLE(name, ...) expands to `static const arm_step name[]`, so the pure-DATA symbols dmr_rx_enter and
    dmr_rx_leave_tbl would be reported as UNDECLARED TX/RX PATHS. Declaring data as a path would encode a falsehood --
    an arm_step table cannot reach a safety interlock, so it can never carry a meaningful one.
    Note: Deliberately NOT applied to call_graph(): the interlock analysis starts only at declared FUNC
    paths and never walks into data, so filtering there would change bench-validated behaviour for
    no gain. Returns None on failure so the scan degrades to NOISY, never to silently passing."""
    try:
        out = subprocess.run([READELF, "-sW", elf], capture_output=True, text=True).stdout
    except OSError:
        return None
    names = {base(f[7]) for f in (l.split() for l in out.split("\n"))
             if len(f) >= 8 and f[3] == "FUNC"}
    return names or None


def base(name):
    """Strip GCC clone suffixes so hw_dmr_tx_relay.isra.0 == hw_dmr_tx_relay.
    Note: Must strip REPEATEDLY and in either order: real symbols look like `.isra.0`, `.constprop.0.isra.0`,
    `.part.0`. Applying `\\.\\d+$` first and then requiring `\\.(isra|...)\\.\\d+$` can never match afterwards — every
    cloned path would report MISSING *and* UNDECLARED at the same time."""
    prev = None
    while prev != name:
        prev = name
        name = re.sub(r"\.(isra|part|constprop|cold)(\.\d+)?$", "", name)
        name = re.sub(r"\.\d+$", "", name)
    return name

def reaches(g, start, target, seen=None):
    """does `start` reach `target` anywhere in its call tree?"""
    if seen is None: seen = set()
    for cand in [n for n in g if base(n) == start]:
        stack = [cand]
        while stack:
            n = stack.pop()
            if n in seen: continue
            seen.add(n)
            if base(n) == target: return True
            for c in g.get(n, ()):
                if c not in seen: stack.append(c)
    return False

def present(g, name):
    return any(base(n) == name for n in g)

def main(argv):
    if len(argv) < 2:
        print(__doc__); return 2
    elf = argv[1]
    update = "--update" in argv
    if not os.path.exists(elf):
        print(f"txrx_census: {elf} not found — build the monitor first"); return 2

    g = call_graph(elf)
    with open(BASELINE) as f:
        decl = json.load(f)

    observed = {}
    for name in decl["paths"]:
        if not present(g, name):
            observed[name] = None                      # gone (or inlined away entirely)
            continue
        observed[name] = sorted(k for k in INTERLOCKS if reaches(g, name, k))

    fails = []

    # 1. declared paths that vanished
    for name, got in observed.items():
        if got is None:
            fails.append(f"DECLARED PATH MISSING from the image: {name} "
                         f"(renamed, deleted, or fully inlined — update the baseline deliberately)")

    # 2. interlock regressions
    for name, got in observed.items():
        if got is None: continue
        was = decl["paths"][name].get("interlocks", [])
        lost = [i for i in was if i not in got]
        if lost:
            fails.append(f"INTERLOCK LOST: {name} no longer reaches {', '.join(lost)} "
                         f"— this is the 'fix landed in the wrong path' regression class")

    # 3. new paths nobody declared, found by the same naming pattern the review used
    # + dmr_tx_: `dmr_.*_tx` needs a "_tx" AFTER "dmr_", so no dmr_tx_* name (dmr_tx_pump, dmr_tx_drain_to_terminator —
    #   the loops that relay while the PA is keyed) could otherwise be reported
    pat = re.compile(r"^(hw_dmr_tx_|dmr_tx_|dmr_.*_tx|.*_tx_run|dmr_rx_|hw_.*_rx|dpmr_rx_|aes_rx_|rx_observe|rx_push_observe)")
    seen_new = set()
    funcs = func_symbols(elf)          # None => filter unavailable, scan stays unfiltered
    for n in g:
        b = base(n)
        if b in decl["paths"] or b in decl.get("ignore", []) or b in seen_new: continue
        if funcs is not None and b not in funcs: continue   # a const table is not a path
        if pat.match(b):
            seen_new.add(b)
            fails.append(f"UNDECLARED PATH: {b} — a new TX/RX entry point appeared. "
                         f"Add it to txrx_paths.json with a ROLE, or retire it.")

    # ---- report ----
    roles = {}
    for name, meta in decl["paths"].items():
        roles.setdefault(meta.get("role", "?"), []).append(name)
    print(f"TX/RX path census  ({elf})")
    for role in ("PRODUCTION", "EXPERIMENT", "SUBSTEP", "RX"):
        if role not in roles: continue
        print(f"\n  {role} ({len(roles[role])})")
        for name in sorted(roles[role]):
            got = observed.get(name)
            if got is None:
                print(f"    {name:34s} -- MISSING --"); continue
            marks = " ".join(("+" if k in got else ".") + k for k in INTERLOCKS)
            print(f"    {name:34s} {marks}")
    print("\n  key: +reaches  .does-not-reach")
    for k, v in INTERLOCKS.items():
        print(f"    {k:20s} {v}")
    n_tx = sum(len(v) for r, v in roles.items() if r in ("PRODUCTION", "EXPERIMENT"))
    print(f"\n  live DMR/dPMR TX paths: {n_tx}")

    if update:
        for name, got in observed.items():
            if got is not None:
                decl["paths"][name]["interlocks"] = got
        with open(BASELINE, "w") as f:
            json.dump(decl, f, indent=2, sort_keys=True)
            f.write("\n")
        print("\n  baseline UPDATED (deliberate — make sure each change is intended)")
        return 0

    if fails:
        print("\n  ⛔ FAIL")
        for x in fails: print(f"    {x}")
        return 1
    print("\n  PASS — no new paths, none missing, no interlock lost")
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))

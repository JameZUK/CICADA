#!/usr/bin/env python3
"""cmd_shadow.py — find SUBCOMMANDS THAT CAN NEVER RUN: an `else if` arm whose condition is identical
to an earlier arm in the SAME chain, so the second handler is unreachable.

WHY
---
An unreachable subcommand voids bench arms silently: in `if(layout){...} else if(layout==2){...}` the second arm is
UNREACHABLE, and two "independent" captures turn out to be ONE arm — days of work on a probe that never ran.
`-Wduplicated-cond` catches the numeric form; it does NOT catch the string form, because `streq(m,"rxpump")` is a
function call and GCC will not assume two calls return the same value.

Note: THE COMPARISON MUST BE THE WHOLE CONDITION, and only between SIBLING arms of one if/else-if chain. Simpler rules
lie:
   1. "same literal twice anywhere in the function" -> 27 hits, essentially ALL false. Repeats live in
      DIFFERENT outer branches (`streq(argv[2],"off")` under `rxc` and again under `rxpump`) and are
      perfectly reachable.
   2. "same literal at the same brace depth in one chain" -> still wrong: cmd_mic has three arms all
      starting `streq(s,"bias")` but distinguished by `&& streq(argv[2],"off"/"on")` and a fallthrough.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

def chains(body):
    """Yield [(offset, condition_text), ...] for each if/else-if chain in `body`.

    Note: MUST TRACK BRACE DEPTH. Scanning every `if (` in the function, including ones NESTED inside an arm's body,
    lets those break/redirect the chain — so the real top-level chain is never assembled and the tool reports PASS on a
    case already confirmed by reading. A chain is a set of arms at the SAME brace depth joined by `else`; nested `if`s
    at depth+1 must not disturb it."""
    n = len(body)
    open_chain = {}          # depth -> list currently being built
    out, i, depth = [], 0, 0
    pat = re.compile(r'\bif\s*\(')
    while i < n:
        ch = body[i]
        if ch == '{': depth += 1; i += 1; continue
        if ch == '}':
            depth -= 1
            i += 1
            continue
        m = pat.match(body, i)
        if not m:
            i += 1; continue
        pre = body[max(0, i-8):i]
        attached = bool(re.search(r'\belse\s*$', pre))
        j, pd = m.end(), 1
        while j < n and pd:
            if body[j] == '(': pd += 1
            elif body[j] == ')': pd -= 1
            j += 1
        cond = re.sub(r'\s+', ' ', body[m.end():j-1]).strip()
        if attached and depth in open_chain:
            open_chain[depth].append((i, cond))
        else:
            lst = [(i, cond)]
            open_chain[depth] = lst
            out.append(lst)
        i = j
    return out

def scan(path):
    src = open(path, errors='replace').read()
    hits = []
    for m in re.finditer(r'\n(?:static\s+)?\w[\w \*]*\b(cmd_\w+)\s*\([^;]*?\)\s*\{', src):
        start = m.end(); depth = 1; i = start
        while i < len(src) and depth > 0:
            if src[i] == '{': depth += 1
            elif src[i] == '}': depth -= 1
            i += 1
        body = src[start:i-1]
        base_line = src[:start].count('\n') + 1
        for chain in chains(body):
            seen = {}
            for off, cond in chain:
                if 'streq' not in cond:          # only subcommand dispatch interests us
                    continue
                if cond in seen:
                    hits.append((path, m.group(1), cond,
                                 base_line + body[:seen[cond]].count('\n'),
                                 base_line + body[:off].count('\n')))
                else:
                    seen[cond] = off
    return hits

def main(argv):
    files = argv[1:] or []
    if not files:
        files = sorted(fwsrc.path(f) for f in fwsrc.names()
                       if f.endswith(".inc.c") or f == "main.c")
    allhits = []
    for f in files:
        allhits += scan(f)
    print("subcommand shadow check (identical conditions in one if/else-if chain)")
    for path, fn, cond, first, dup in allhits:
        short = os.path.basename(path)
        c = cond if len(cond) < 70 else cond[:67] + "..."
        print(f"  ⛔ {short}:{dup}  in {fn}()  UNREACHABLE — `{c}` already handled at line {first}")
    if not allhits:
        print("  PASS — every subcommand arm in every chain is reachable")
        return 0
    print(f"\n  ⛔ FAIL: {len(allhits)} unreachable subcommand arm(s).")
    print("     Give the shadowed arm a distinct name, or delete it. Do NOT reorder blindly —")
    print("     the FIRST arm is the one that has been running, so it is the tested behaviour.")
    return 1

if __name__ == "__main__":
    sys.exit(main(sys.argv))

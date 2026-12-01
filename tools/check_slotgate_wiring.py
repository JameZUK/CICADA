#!/usr/bin/env python3
"""check_slotgate_wiring — every DMR TX key-down path must ARM the TDMA slot gate, not just one.

ONE ARMED PATH OUT OF SEVERAL IS INDISTINGUISHABLE FROM A DEAD GATE. With the arm on one key path and not on the one the
bench keys with (`dmr2 tx` -> DMR_DRIVER.tx_key => dmr_drv_tx_key), a keyed A/B reads

    TX slot gate: ON   last TX gated 0 RF_TIMING edges   EXTI0 entries=82
    TX: relayed=337 keyed=20011ms          RX: rx-delivered=442 rx-decoded=442

82 is exactly the 50+32 of the two software selftests — nothing from a 20 s key. That reads like a DEVICE failure (PD0 /
RF_TIMING not toggling) and is not one: every counter behind the gate reads zero, the TX still works, and the
honest-looking conclusion points at the hardware. A capability wired to nothing has no runtime symptom, and a rule
enforced at call sites is re-broken by the next call site (as for the nonce chokepoint in voice.inc.c), so the set of
call sites is what gets gated.

WHAT IT CHECKS. It classifies every function in firmware/monitor/*.inc.c that keys the PA (`.dir = HW_TX` passed to
hw_apply) and asks whether it is a DMR TX:

    DMR TX key path  ==  keys the PA  AND  ( sets `g_mode = MODE_DMR` (via mon_set_mode)  OR  calls hw_leave_dmr_tx() )

Both halves are needed. g_mode alone misses a key path that never assigns g_mode; hw_leave_dmr_tx alone misses
dmr_drv_tx_key, because that driver splits key and un-key across two functions. Analog TX, the carrier tests and the hop
keying satisfy neither and are correctly ignored — they are not TDMA and gating them to slots would be wrong.

Every such function must contain `slotgate_arm(`, unless it is in EXEMPT below with a reason.

Note: IT IS NOT A PINNED NAME LIST. A new DMR TX key path is classified by what it DOES, so it fails this gate on its
first build rather than on a bench run weeks later.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

SRC = pathlib.Path(fwsrc.MON)

# name -> why it keys the PA in DMR mode and yet must NOT arm the slot gate.
EXEMPT = {
    "cmd_dmr2": "the `dmr2 ber` branch keys a CONTINUOUS SCT-generated test pattern (WORK_MODE=TX + "
                "Debug byte, no LC, no burst, no vocoder). Chopping it to TDMA slots would change what "
                "the BER measurement measures, so it is deliberately un-gated. The `dmr2 tx` branch in "
                "the same function does NOT key directly — it goes through DMR_DRIVER.tx_key, which is "
                "checked on its own.",
}


def functions(text):
    """(name, body) for every top-level function. Crude but sufficient: a line at column 0 that
    ends in `{` and has a `(` — the same shape every function in these files is written in."""
    lines = text.splitlines()
    out, cur, start = [], None, 0
    for i, l in enumerate(lines):
        # ...or the head on its own line with the `{` opening the NEXT one (the tree's other brace style, ~100
        #   functions): otherwise such a key path is merged into the function above it and borrows its arm
        nxt = lines[i + 1] if i + 1 < len(lines) else ""
        # the head judged with its trailing comment gone: a head written `static void f(void){   /* note */` would
        #   otherwise not be a head, merge into the function above and borrow its arm
        l = re.sub(r"//.*$", "", re.sub(r"/\*.*?(?:\*/|$)", "", l))
        nxt = re.sub(r"//.*$", "", re.sub(r"/\*.*?(?:\*/|$)", "", nxt))
        head = (re.match(r"^[A-Za-z_].*\)\s*\{\s*$", l) and "(" in l) or \
               (re.match(r"^[A-Za-z_][^;]*\)\s*$", l) and "(" in l and re.match(r"^\{", nxt))
        if head:
            if cur is not None:
                out.append((cur, "\n".join(lines[start:i])))
            m = re.search(r"([A-Za-z_][A-Za-z_0-9]*)\s*\(", l)
            cur, start = (m.group(1) if m else l.strip()), i
    if cur is not None:
        out.append((cur, "\n".join(lines[start:])))
    return out


def arms(body):
    """an arm is a STATEMENT, not a substring: `/* slotgate_arm(apc); */` and `if(0) slotgate_arm(apc);` both pass
    `"slotgate_arm(" in body`, with the TDMA gate dead on the shipped path."""
    # LIVE code (check_tx_pllpoll.live_code: dead #if arms and comments gone — `#if 0\n slotgate_arm()` must fail), and
    #   not behind a braceless guard on the previous line (`if(g_apc_cap == 0xFFu)\n slotgate_arm(apc);`)
    import check_tx_pllpoll as _pp
    b = _pp.live_code(body)
    lines = b.split("\n")
    for i, ln in enumerate(lines):
        if not re.match(r"\s*(?:\{\s*)?slotgate_arm\(", ln):
            continue
        _pos = sum(len(x) + 1 for x in lines[:i]) + ln.index("slotgate_arm(")
        if _pp.guarded_at(b, _pos):   # the shared rule (it also catches a ternary continuation)
            continue
        # ...nor inside a CONDITIONAL block (`if(0){\n slotgate_arm(apc);\n}`), nor after an unconditional `return;` in
        #   its own block (dead code on the shipped path). A plain scope block is fine.
        pos = sum(len(x) + 1 for x in lines[:i]) + ln.index("slotgate_arm(")
        # EVERY enclosing block up to the function head, not the innermost alone: `if(g_never){ { ...;
        #   slotgate_arm(apc); } }`, a `return;` in an outer block and a `goto out;` ahead must all fail
        dead = False
        while not dead:
            d, k = 0, pos - 1
            while k >= 0:
                if b[k] == "}": d += 1
                elif b[k] == "{":
                    if d == 0: break
                    d -= 1
                k -= 1
            if k < 0:
                break
            head = b[:k].rstrip()
            fhead = re.search(r"^\s*static\b[^;{}]*\)\s*$", head[head.rfind("\n") + 1:])
            # the block head by the SHARED rule (check_tx_pllpoll._block_head: balanced parens, so a
            #   `for(int i = 0; i < 0; i++){` zero-trip loop is a condition — a `[^;{}]` class cannot match its header)
            if not fhead and _pp._block_head(b, k)[0] == "cond":
                dead = True; break
            seg, dd = b[k + 1:pos], 0
            for m in re.finditer(r"[{}]|\b(?:return|goto|break)\b[^;]*;", seg):
                t = m.group(0)
                if t == "{": dd += 1
                elif t == "}": dd -= 1
                elif dd == 0 and re.search(r"(?:^|[;{}])\s*$", seg[:m.start()]):
                    dead = True; break
            if fhead:
                break
            pos = k
        if dead:
            continue
        return True
    return False


def scan():
    keyed, missing = [], []
    for path in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))):
        text = path.read_text()
        for name, body in functions(text):
            if not re.search(r"\.dir\s*=\s*HW_TX", body):
                continue
            is_dmr = re.search(r"g_mode\s*=\s*MODE_DMR|mon_set_mode\(\s*MODE_DMR\s*\)", body) or "hw_leave_dmr_tx(" in body
            if not is_dmr:
                continue
            keyed.append((path.name, name))
            if arms(body) or name in EXEMPT:
                continue
            missing.append((path.name, name))
    return keyed, missing


def main():
    keyed, missing = scan()
    if not keyed:
        print("⛔ check_slotgate_wiring: found NO DMR TX key paths at all — the classifier has rotted")
        print("   (it looks for `.dir = HW_TX` plus `g_mode = MODE_DMR` or hw_leave_dmr_tx). A gate")
        print("   that matches nothing passes everything; treat this as a FAILURE, not a clean run.")
        return 1
    for f, n in keyed:
        tag = "EXEMPT" if n in EXEMPT else ("arms" if (f, n) not in missing else "⛔ NO ARM")
        print("  %-18s %-26s %s" % (f, n, tag))
    if missing:
        print()
        for f, n in missing:
            print("⛔ %s:%s keys the PA for a DMR TX but never calls slotgate_arm()." % (f, n))
        print("   The TDMA slot gate is then DEAD on that path — and dead on one path looks exactly")
        print("   like dead everywhere: `hw txstat` reports 0 gated edges and the TX still works.")
        print("   Add slotgate_arm(apc) immediately after the hw_apply that keys, passing the SAME")
        print("   apc local (the gate caches it as the APC the key was made with). If the path")
        print("   genuinely must not be slot-gated, add it to EXEMPT with the reason.")
        return 1
    print("check_slotgate_wiring: OK — %d DMR TX key path(s), all armed or exempt" % len(keyed))
    return 0


def selftest():
    """Fault injection: break each half of the invariant and confirm the gate says so."""
    import textwrap
    CASES = [
        ("a new DMR TX key path with no arm", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=0x30 }; hw_apply(&t); }
            }
        """),
        ("...the same path WITH the arm", False, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  slotgate_arm(apc); }
            }
        """),
        ("...a split driver: keys here, un-keys elsewhere, no arm", True, """
            static void drv_key(const engine_ctx *c){
                g_mode = MODE_DMR;
                { hw_target t = { .khz=c->khz, .dir = HW_TX, .narrow=1, .apc=1 }; hw_apply(&t); }
            }
        """),
        ("...the arm commented out", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  /* slotgate_arm(apc); */ }
            }
        """),
        ("...the arm behind if(0)", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  if(0) slotgate_arm(apc); }
            }
        """),
        ("...the arm under #if 0", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
#if 0
                  slotgate_arm(apc);
#endif
                }
            }
        """),
        ("...the arm behind a braceless if", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  if(g_apc_cap == 0xFFu)
                  slotgate_arm(apc); }
            }
        """),
        ("...the arm inside if(0){ }", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  if(g_never) {
                  slotgate_arm(apc);
                  } }
            }
        """),
        ("...the arm after an unconditional return", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  return;
                  slotgate_arm(apc); }
            }
        """),
        ("...a guarded early return before the arm (must PASS)", False, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  if(!g_tx_active){ g_txk_refused++; return; }
                  slotgate_arm(apc); }
            }
        """),
        ("...the arm in a plain scope inside if(g_never){ }", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  if(g_never){ { uint8_t a2 = apc;
                  slotgate_arm(a2); } } }
            }
        """),
        ("...an unconditional return in an OUTER block ahead of the arm", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  return;
                  { slotgate_arm(apc); } }
            }
        """),
        ("...a goto ahead of the arm", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  goto out;
                  slotgate_arm(apc); }
            out: ;
            }
        """),
        ("...an unarmed path with a next-line brace after an armed one", True, """
static void good_tx(uint32_t khz){
    g_mode = MODE_DMR;
    { uint8_t apc = 0x30;
      hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
      slotgate_arm(apc); }
}
static void newpath_tx(uint32_t khz)
{ mon_set_mode(MODE_DMR);
  { hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=0x30 }; hw_apply(&t); }
}
        """),
        ("...the arm behind a ternary continuation", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  g_never ? (void)0 :
                  slotgate_arm(apc); }
            }
        """),
        ("...the arm behind a short-circuit && (B20-5: on the next line, so the SHARED rule is what kills it)", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  g_never &&
                  slotgate_arm(apc); }
            }
        """),
        ("...the arm in a zero-trip for(;;) block", True, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  for(int i = 0; i < 0; i++){
                  slotgate_arm(apc); } }
            }
        """),
        ("...an unarmed path whose head carries a trailing comment, after an armed one", True, """
static void good_tx(uint32_t khz){
    g_mode = MODE_DMR;
    { uint8_t apc = 0x30;
      hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
      slotgate_arm(apc); }
}
static void newpath_tx(uint32_t khz){   /* #999 a new key path */
  mon_set_mode(MODE_DMR);
  { hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=0x30 }; hw_apply(&t); }
}
        """),
        ("...a nested plain scope with a guarded return (must PASS)", False, """
            static void newpath_tx(uint32_t khz){
                g_mode = MODE_DMR;
                { uint8_t apc = 0x30;
                  hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=apc }; hw_apply(&t);
                  if(!g_tx_active){ g_txk_refused++; return; }
                  { uint8_t a2 = apc;
                  slotgate_arm(a2); } }
            }
        """),
        ("...an ANALOG TX key path (must NOT be required to arm)", False, """
            static int analog_tx(uint32_t khz){
                { hw_target t = { .khz=khz, .dir = HW_TX, .narrow=0, .apc=0x30 }; hw_apply(&t); }
                return 0;
            }
        """),
        ("...a DMR path that only DISARMS (hw_leave_dmr_tx, no g_mode)", True, """
            static int sct_commanded(uint32_t khz, uint8_t cc){
                { hw_target t = { .khz=khz, .dir = HW_TX, .narrow=1, .apc=2 }; hw_apply(&t); }
                hw_leave_dmr_tx(khz, cc);
                return 0;
            }
        """),
    ]
    bad = 0
    for name, expect, body in CASES:
        src = textwrap.dedent(body).lstrip()
        hit = False
        for fn, fbody in functions(src):
            if not re.search(r"\.dir\s*=\s*HW_TX", fbody):
                continue
            if not (re.search(r"g_mode\s*=\s*MODE_DMR|mon_set_mode\(\s*MODE_DMR\s*\)", fbody) or "hw_leave_dmr_tx(" in fbody):
                continue
            if not arms(fbody) and fn not in EXEMPT:
                hit = True
        ok = (hit == expect)
        print("  %-56s -> %s" % (name, ("caught" if hit else "correctly allowed") if ok else
                                 ("*** FALSE POSITIVE ***" if hit else "*** NOT CAUGHT ***")))
        bad += 0 if ok else 1

    # and the live tree must itself be clean — a selftest that only ever sees synthetic input has
    #   never met the code it guards.
    keyed, missing = scan()
    print("  %-56s -> %s" % ("the real tree classifies >=3 DMR TX key paths",
                             "%d found" % len(keyed) if len(keyed) >= 3 else "*** ONLY %d ***" % len(keyed)))
    bad += 0 if len(keyed) >= 3 else 1
    print("  %-56s -> %s" % ("the real tree has no unarmed DMR TX key path",
                             "clean" if not missing else "*** %d UNARMED ***" % len(missing)))
    bad += 0 if not missing else 1
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())

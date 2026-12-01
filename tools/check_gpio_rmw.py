#!/usr/bin/env python3
"""check_gpio_rmw — no read-modify-write of a GPIO output register, and PE5 (the external-PA enable) never in an audio mask.

GPIOE carries PE5 (external-PA enable) and PE6 (antenna T/R) beside the panel's PE1 (PF1) and the amp pins PE3/PE4. Two
defects of one family:
  1. `ODR |= bit` is a read-modify-write of the WHOLE port. Run from the console thread every 10 ms (km_poll) and inside
     the keyed analog over, a preemption between the read and the write (the SysTick interlock, the EXTI0 slot gate, the
     service thread's un-key) writes a stale PE5/PE6 back: PE5 HIGH again after an un-key.
  2. an "amp pins LOW" BRR that includes PE5 (usb_audio_route(), from the USB poll at any time) drops the PA mid-over,
     and an `ampcfg 38` that names it can drive PE5 HIGH on unplug.
Rules: (1) no `|=`, `&=` or `^=` on a GPIO ODR (base + 0x0C, by address, by `base+0x0Cu` or by GPIO_ODR()) anywhere in
firmware/monitor — use BSRR (+0x10) / BRR (+0x14); (2) usb_audio_route() and cmd_ampcfg() never name bit 5;
(3) the shared CONFIG registers too: cfg_out() and cfg_in_pu() (panel, no bus) and rf_sda_out()/rf_sda_in() (the AT1846S
SDA flip on GPIOB CRL, beside PB0 backlight / PB1-2 keypad rows) do their CR read-modify-write with interrupts masked —
an unguarded one preempted across the other writes the old SDA direction back.

(4) the PROBE TOOLS never re-configure a control pin: every literal (port,pin) handed to cfg_in_pu()/cfg_in_pd() and
every entry of a probe table (CP/DED/DP) in panel.inc.c / cmd_sys.inc.c is checked against mon.h's pin_ctl_owned() (a
key monitor that pulls PE5, the external-PA enable, HIGH keys the PA; keys map PA8/PC6/PB8), and ledscan's pin walk must
consult pin_probe_drive_forbidden().

(5) a rail cut is an SCT reset: every function that calls pin_rf_power(0) also calls sct_new_lifetime(); and
cmd_adcsweep skips pin_ctl_owned() pins and restores the GPIO CRLs it re-moded (otherwise PC3 power-hold, PC4 RX front
end, PA4 DAC0 APC and PA6/7 stay analog inputs until reboot).

(6) the remaining shared mode RMWs are masked and skip-if-unchanged: mon.h gpio_cfg() (PA7 audio gate: the GUI's FM view
AND the service thread's squelch) and rcu_gpio_on(), panel cfg_in_pd(), audio i2c_pins_init() (GPIOB CRL beside PB4, the
AT1846S SDA); and every function in audio.inc.c that issues an I2C START holds g_i2c. Every I2C caller (hw mode, audio
rx, the PTT-profile entry in dispatch(), the GUI FM view) runs on the console thread, so g_i2c is defence for a second
I2C thread, not the fix of an observed race.
(6b) the lock BRACKETS the bus, checked by a path-aware token walk, not by presence: every i2c_start() AND every
i2c_pins_init() (it drives SCL/SDA high — mid-transaction that is a START/STOP) runs with g_i2c held, and no `return`
leaves it held (a dropped unlock on an early return would wedge any other thread that takes g_i2c).

(7) kernel.inc.c's bus statistics (g_bus_t0/who/line, hold/wait maxima, long holds, handoffs) are fed by g_bus ONLY: a
g_adc take would overwrite the stamp of a g_bus hold in progress and the stall record would name the wrong holder.

  check_gpio_rmw.py             gate the tree
  check_gpio_rmw.py --selftest  each rule broken in turn must FAIL
"""
import glob, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# the offset in any spelling (+0x0Cu, +0xCu, +12u, +12), the address with UL / 0X
ODR_OFF = r"\+\s*(?:0[xX]0?[Cc]|12)[uUlL]*\s*\)\s*\)?"
ODR_REG = r"REG\(\s*0[xX]4001[0-9A-Fa-f]{2}0[Cc][uUlL]*\s*\)"
ODR_RMW = [re.compile(ODR_OFF + r"\s*[|&^]="),                                    # *(...)(base+0x0Cu) |=
           re.compile(ODR_REG + r"\s*[|&^]="),                                     # REG(0x4001180Cu) |=
           re.compile(r"GPIO_ODR\([^;]*?\)\s*[|&^]="),
           re.compile(r"\b[A-Z][A-Z0-9]*_ODR\b\s*[|&^]=")]                         # a named ODR macro (GD_ODR,
                                                                                   # GPIOA_ODR)


def body(src, sig):
    m = re.search(sig, src)
    if not m:
        return None
    i = src.index("{", m.end() - 1); d = 0
    for j in range(i, len(src)):
        d += src[j] == "{"; d -= src[j] == "}"
        if d == 0:
            return src[i:j + 1]
    return None


def strip(c):
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", c, flags=re.S))


def _strip_lits(c):
    """Blank string and char literals (keep the quotes) so a brace inside one cannot end a body early."""
    c = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', c)
    return re.sub(r"'(?:\\.|[^'\\\n])'", "''", c)


def i2c_bracket_faults(b, mutex="g_i2c", prims=True):
    """Walk lock/unlock/exit/start/pins tokens through the braces of ONE function body (outer braces included).
    The walk would fail OPEN on five shapes; each is a path rule:
      - a block left by return/break/continue/goto with g_i2c held more than at the innermost LOOP's entry (return: at
        all) is a leak; a block that ends in such an exit restores the count it was entered with (that path left);
      - an if-block that changes the held count must be matched by its else (both arms agree), else it is a
        conditional lock/unlock; so must any loop body (balanced per iteration);
      - the function's closing brace with g_i2c still held is a leak (a void function with no return);
      - an unbraced `if(...) k_mutex_lock/unlock(&g_i2c)` is a conditional lock and is refused outright.
    The same walk serves any mutex (`mutex=`, e.g. g_bus over one scan-pass loop body in check_wait_budgets);
    `prims=False` drops the I2C-primitive tokens. Messages name the mutex walked."""
    M = re.escape(mutex)
    out = []
    if re.search(r"\b(?:if|else|for|while)\b[^;{}]*?\)?\s*k_mutex_(?:un)?lock\(&" + M + r"\)", b) and \
       re.search(r"\b(?:if\s*\([^;{}]*\)|else)\s*k_mutex_(?:un)?lock\(&" + M + r"\)", b):
        out.append("takes or releases g_i2c under an unbraced condition (a conditional lock)")
    held, stack = 0, []           # stack entries: [entry_held, exited, is_loop, kind, pend_else]
    pending_if = None             # (entry_held, result) of the if-block just closed, awaiting a possible `else`
    toks = re.finditer(r"k_mutex_lock\(&" + M + r"\)|k_mutex_unlock\(&" + M + r"\)|\b(?:return|break|continue|goto|else)\b|[{}]" +
                       (r"|\bi2c_start\(\)|\bi2c_pins_init\(\)|"
                       # every bus primitive, not only the two that begin a transaction: a STOP, a byte or a bus clear
                       # outside g_i2c lands inside ANOTHER thread's transaction
                       r"\bi2c_stop\(\)|\bi2c_wrbyte\(|\bi2c_rdbyte\(|\bi2c_bus_clear\(\)" if prims else ""), b)
    def _no_else(p):
        # an if-block that changes the held count with NO else is a conditional lock/unlock: carrying the if-arm's count
        # forward would treat the branch as always taken.
        if p is not None and p[1] is not None and p[1] != p[0]:
            out.append("an if-block with no else changes the g_i2c held count (a conditional lock/unlock)")
    for t in toks:
        s, pos = t.group(0), t.start()
        if s not in ("else", "{", "}"):
            _no_else(pending_if); pending_if = None
        elif s == "}" and pending_if is not None:
            _no_else(pending_if); pending_if = None       # the enclosing block closes: the inner if had no else
        if s == "{":
            q = pos                                        # a `)` before the brace: walk back over the balanced
            while q > 0 and b[q - 1] in " \t\n": q -= 1    # parens, so `for(i=0;i<3;i++){` is seen as a loop (the `;`
            if q > 0 and b[q - 1] == ")":                   # header (a `)` inside it would end the head at `i++)`)
                dd = 0
                for q in range(q - 1, -1, -1):
                    dd += b[q] == ")"; dd -= b[q] == "("
                    if dd == 0: break
            head = b[max(0, b.rfind(";", 0, q), b.rfind("}", 0, q), b.rfind("{", 0, q)) + 1:pos]
            is_loop = bool(re.search(r"\b(?:for|while)\s*\(|\bdo\s*$", head))
            kind = "else" if re.search(r"\belse\s*$", head) else ("if" if re.search(r"\bif\s*\(", head) else "blk")
            ent = held
            if kind == "else" and pending_if is not None:
                ent = pending_if[0]; held = ent
            elif kind != "else":
                _no_else(pending_if)                       # a new block, not the else: the if had none
            stack.append([ent, False, is_loop, kind, pending_if if kind == "else" else None])
            pending_if = None
        elif s == "}":
            if not stack:
                continue
            ent, exited, is_loop, kind, pif = stack.pop()
            result = None if exited else held
            if not stack:                                   # the function's own closing brace
                if result is not None and result > 0:
                    out.append("ends with g_i2c still held (no unlock on the fall-through path)")
                held = 0; continue
            if kind == "if":
                pending_if = (ent, result)
                held = ent if result is None else result
            elif kind == "else" and pif is not None:
                a, bb = pif[1], result
                if a is not None and bb is not None and a != bb:
                    out.append("an if/else leaves g_i2c held on one arm and released on the other")
                held = ent if (a is None and bb is None) else (a if bb is None else bb)
            else:
                if result is not None and result != ent:
                    out.append("a %s changes the g_i2c held count (lock and unlock not paired inside it)"
                               % ("loop body" if is_loop else "block"))
                held = ent if result is None else result
            continue
        elif s == "else":
            continue
        elif s.startswith("k_mutex_lock"):
            held += 1
        elif s.startswith("k_mutex_unlock"):
            held -= 1
        elif s in ("return", "break", "continue", "goto"):
            if s in ("return", "goto"):
                if held > 0: out.append("%ss with g_i2c still held" % s)
            else:
                loop_ent = next((e[0] for e in reversed(stack) if e[2]), 0)
                if held > loop_ent: out.append("%ss out of a loop with g_i2c still held" % s)
            if stack: stack[-1][1] = True
        elif held <= 0:
            out.append("calls %s without holding g_i2c" % s)
    return sorted(set(o.replace("g_i2c", mutex) for o in out))


def check(files):
    bad = []
    for name, src in files.items():
        s = strip(src)
        for rx in ODR_RMW:
            for m in rx.finditer(s):
                line = s.count("\n", 0, m.start()) + 1
                bad.append("%s:~%d read-modify-write of a GPIO ODR (`%s`) — use BSRR/BRR" % (name, line, m.group(0)))
        # the long-hand RMW `X = X | b` / `X = (X & ~m) | v` on an ODR lvalue, not only compound ops
        for m in re.finditer(r"(?P<lv>%s|\bGPIO_ODR\([^;()]*\)|\b[A-Z][A-Z0-9]*_ODR\b)\s*=(?!=)(?P<rhs>[^;]*);" % ODR_REG, s):
            lvt = re.sub(r"\s+", "", m.group("lv"))
            if lvt in re.sub(r"\s+", "", m.group("rhs")):
                line = s.count("\n", 0, m.start()) + 1
                bad.append("%s:~%d read-modify-write of a GPIO ODR written long-hand (`%s`) — use BSRR/BRR"
                           % (name, line, m.group(0)[:60]))
    for fn, sig in (("panel.inc.c", r"static void cfg_out\(int port,int pin\)\{"),
                    ("panel.inc.c", r"static void cfg_in_pu\(int port,int pin\)\{"),
                    ("rf.inc.c", r"static void rf_sda_out\(void\)\{"),
                    ("rf.inc.c", r"static void rf_sda_in\(void\)\{"),
                    ("panel.inc.c", r"static void cfg_in_pd\(int port,int pin\)\{"),
                    ("audio.inc.c", r"static void i2c_pins_init\(void\)\{"),
                    ("mon.h", r"static inline void gpio_cfg\(uint32_t port, uint32_t pin, uint32_t cfg4\)"),
                    ("mon.h", r"static inline void rcu_gpio_on\(uint32_t port\)"),
                    # the CR RMWs outside rule 6's list
                    ("rf.inc.c", r"static void rf_cfg_out\(uint32_t port,uint32_t pin\)\{"),
                    ("rf.inc.c", r"static void rf_ensure\(void\)\{"),
                    ("adc.inc.c", r"static void adc_pin_analog\(uint32_t ch\)\{"),
                    ("st7735.c", r"static void gpio_out\(void\)\{")):
        b = body(strip(files.get(fn, "")), sig)
        if b is None:
            bad.append("%s: %s not found" % (fn, sig)); continue
        if not re.search(r"mon_irq_save\(\)|cpsid i", b):
            bad.append("%s: %s does its GPIO CR read-modify-write with interrupts enabled — another thread's CR write "
                       "lands between the read and the write" % (fn, sig.split("\\(")[0].split()[-1]))
    # no raw GPIO CR read-modify-write outside a masked span. Every CR lvalue is resolved (cr_rmw_sites) — the literal
    # `REG(0x..) = (REG(0x..)` spelling, the named macros (GPIOA_CRL, GD_CRL, GPIOC_CRL, ...), `&=`/`|=` and `*cr` — and
    # must sit inside a save..restore span of its own function (not after a mon_irq_save() anywhere earlier in the
    # file).
    bad += cr_rmw_sites(files)
    a = files.get("audio.inc.c", "")
    for sig, what in ((r"static void usb_audio_route\(int present\)\{", "usb_audio_route"),
                      (r"static void cmd_ampcfg\(int argc, char \*argv\[\]\)\{", "cmd_ampcfg")):
        b = body(a, sig)
        if b is None:
            bad.append("%s() not found in audio.inc.c" % what); continue
        if re.search(r"1u?\s*<<\s*5\b|gpio_cfg\(\s*4\s*,\s*5\s*,", strip(b)):
            bad.append("%s() names PE5 (bit 5) — the external-PA enable is never an audio pin" % what)
    # rule 6b: every I2C START is issued under g_i2c (one owner per transaction). Every unit (one translation unit: a
    # later file can call i2c_start unseen), multi-line and __attribute__-prefixed signatures, literals blanked before
    # the brace walk.
    for uname, usrc in sorted(files.items()):
        if not uname.endswith((".inc.c", ".c")):
            continue
        sa = _strip_lits(strip(usrc))
        if "g_i2c" not in sa and not re.search(r"\bi2c_(?:start|pins_init|stop|wrbyte|rdbyte|bus_clear)\(", sa):
            continue                                  # every primitive, or a STOP-only unit is never walked
        for m in re.finditer(r"\n((?:__attribute__\(\([^()]*(?:\([^()]*\))?[^()]*\)\)\s*)?static\s[^;{}()]*?\b(\w+)\s*\([^)]*\)\s*)\{", sa):
            fname = m.group(2)
            if fname in ("i2c_start", "i2c_pins_init", "i2c_stop", "i2c_wrbyte", "i2c_rdbyte", "i2c_bus_clear"):
                continue                              # the primitives themselves (callers hold the lock)
            b = body(sa[m.start():], re.escape(m.group(1)))
            if b:
                for why in i2c_bracket_faults(b):
                    bad.append("%s: %s() %s" % (uname, fname, why))
    # the pin order is bus state: cmd_i2cscan changes it only while it owns g_i2c
    sc = body(_strip_lits(strip(files.get("audio.inc.c", ""))), r"static void cmd_i2cscan\(int argc, char \*argv\[\]\)\{")
    if sc is None:
        bad.append("audio.inc.c: cmd_i2cscan not found")
    else:
        lk, ul = sc.find("k_mutex_lock(&g_i2c)"), sc.rfind("k_mutex_unlock(&g_i2c)")
        for m in re.finditer(r"\bg_i2c_(?:scl|sda)\s*=[^=]", sc):
            if not (0 <= lk < m.start() < ul):
                bad.append("audio.inc.c: cmd_i2cscan changes the I2C pin order outside g_i2c"); break
    # rule 7: the bus statistics belong to g_bus
    k = strip(files.get("kernel.inc.c", ""))
    lk = body(k, r"static void k_mutex_lock_at\(k_mutex \*m, const char \*file, uint16_t line\)")
    ul = body(k, r"static void k_mutex_unlock\(k_mutex \*m\)")
    if lk is None or ul is None:
        bad.append("kernel.inc.c: k_mutex_lock_at / k_mutex_unlock not found")
    else:
        if not re.search(r"if\(fresh && m == &g_bus\)\{\s*g_bus_t0 = g_boot_ms;", lk):
            bad.append("kernel.inc.c: k_mutex_lock_at stamps g_bus_t0/who/line for every mutex (a g_adc take overwrites a "
                       "g_bus hold in progress)")
        if not re.search(r"uint32_t h = \(m == &g_bus\) \?", ul) or "if(m == &g_bus) g_bus_handoffs++" not in ul:
            bad.append("kernel.inc.c: k_mutex_unlock feeds the g_bus hold/handoff statistics from every mutex")
    bad += probe_pins(files)
    return bad


GPIO_CRS = {0x40010800 + o + k for o in (0, 0x400, 0x800, 0xC00, 0x1000, 0x1400, 0x1800) for k in (0, 4)}


def _cr_lvalues(files):
    """The spellings of a GPIO CRL/CRH lvalue in this tree: REG(<addr>) evaluated through the tree's own numeric #defines,
    every `#define NAME REG(<addr>)` whose address is a CR (one source: the definitions, not a list), GPIO_CRL/H(b), *cr."""
    num = {}
    for s0 in files.values():
        # `UL` / `ul` suffixes and a cast in the define (`(uint32_t)0x40010800UL`) count too
        for m in re.finditer(r"^\s*#define\s+(\w+)\s+\(?\s*(?:\(\s*\w+\s*\)\s*)?(0[xX][0-9A-Fa-f]+)[uUlL]*\s*\)?\s*$", s0, re.M):
            num[m.group(1)] = int(m.group(2), 16)

    def ev(e):
        e = re.sub(r"\(\s*(?:volatile\s+)?u?int\d+_t\s*\*?\s*\)", "", e)        # casts
        e = re.sub(r"(0[xX][0-9A-Fa-f]+|\d+)[uUlL]*", r"\1", e)
        e = re.sub(r"\b[A-Za-z_]\w*\b", lambda m: str(num.get(m.group(0), "X")), e)
        try:
            return None if "X" in e else eval(e, {"__builtins__": {}})
        except Exception:
            return None
    names = set()
    for s0 in files.values():
        for m in re.finditer(r"^\s*#define\s+(\w+)\s+REG\(([^)]*)\)", s0, re.M):
            if ev(m.group(2)) in GPIO_CRS:
                names.add(m.group(1))
    return names, ev


def cr_rmw_sites(files):
    names, ev = _cr_lvalues(files)
    lv = r"(?:REG\(\s*(?P<a>[^()]*)\s*\)|\bGPIO_CR[LH]\([^()]*\)|\*\s*cr\b" + \
         (r"|\b(?:%s)\b" % "|".join(sorted(names)) if names else "") + ")"
    bad = []
    keepnl = lambda c: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", lambda k: "\n" * k.group(0).count("\n"), c, flags=re.S))
    for name, src in sorted(files.items()):
        st = keepnl(src)                                    # line numbers stay the source's
        for m in re.finditer(r"(?P<lv>%s)\s*(?P<op>[|&^]?=)(?!=)(?P<rhs>[^;]*);" % lv, st):
            if m.group("a") is not None and ev(m.group("a")) not in GPIO_CRS:
                continue                                    # a REG() that is not a GPIO CR
            lvt = re.sub(r"\s+", "", m.group("lv"))
            # the two sides spelled differently (`REG(0x40010C04u) = REG(0x40010C04) | b`) are the SAME register:
            # compare evaluated addresses, not text
            same = lvt in re.sub(r"\s+", "", m.group("rhs"))
            if not same and m.group("a") is not None:
                la = ev(m.group("a"))
                same = any(ev(r) == la for r in re.findall(r"REG\(\s*([^()]*)\s*\)", m.group("rhs")))
            if m.group("op") == "=" and not same:
                continue                                    # a whole-register write, not a read-modify-write
            if name.endswith(".h") and "#define" in st[st.rfind("\n", 0, m.start()): m.start()]:
                continue
            fstart = max(st.rfind("\nstatic ", 0, m.start()), st.rfind("\n}", 0, m.start()), 0)
            fend = st.find("\n}", m.end()); fend = len(st) if fend < 0 else fend
            pre, post = st[fstart:m.start()], st[m.end():fend]
            sv = max(pre.rfind("mon_irq_save("), pre.rfind("cpsid i"))
            rs = max(pre.rfind("mon_irq_restore("), pre.rfind("msr primask"))   # the inline save is `mrs %0, primask`
            if sv < 0 or rs > sv or not re.search(r"mon_irq_restore\(|cpsie i|msr primask", post):
                bad.append("%s:~%d GPIO CR read-modify-write (`%s`) outside a mon_irq_save..restore span — another "
                           "thread's CR write lands between the read and the write; use gpio_cfg()"
                           % (name, st.count("\n", 0, m.start()) + 1, m.group(0)[:48].replace("\n", " ")))
    return bad


def owned_set(mon_h):
    """(port, pin) pairs mon.h's pin_ctl_owned() returns true for — evaluated from its own case lines (one source)."""
    b = body(strip(mon_h), r"static inline int pin_ctl_owned\(int port, int pin\)\{")
    out = set()
    if not b:
        return None
    for port, expr in re.findall(r"case\s*(\d)\s*:\s*return\s*([^;]+);", b):
        py = expr.replace("||", " or ").replace("&&", " and ")
        for pin in range(16):
            if eval(py, {}, {"pin": pin}):
                out.add((int(port), pin))
    return out


def probe_pins(files):
    bad = []
    own = owned_set(files.get("mon.h", ""))
    if not own:
        return ["mon.h: pin_ctl_owned() not found or empty — the probe tools have no safety list"]
    for fn in ("panel.inc.c", "cmd_sys.inc.c"):
        s = strip(files.get(fn, ""))
        hits = [(m.start(), int(m.group(1)), int(m.group(2)))
                for m in re.finditer(r"\bcfg_in_p[ud]\(\s*(\d+)\s*,\s*(\d+)\s*\)", s)]
        for t in re.finditer(r"static const (?:uint8_t|struct[^}]*\})\s+(?:CP|DED|DP)\b[^=]*=\s*\{(.*?)\};", s, re.S):
            for m in re.finditer(r"\{\s*(\d+)\s*,\s*(\d+)", t.group(1)):
                hits.append((t.start(1) + m.start(), int(m.group(1)), int(m.group(2))))
        for pos, port, pin in hits:
            if (port, pin) in own:
                bad.append("%s:~%d probes P%s%d — a pin this firmware owns (mon.h pin_ctl_owned); a probe must never "
                           "re-configure it (a probe once pulled PE5, the PA enable, high)"
                           % (fn, s.count("\n", 0, pos) + 1, "ABCDEFG"[port], pin))
    # the list must name the buses the firmware drives: the SCT HPI (PD2-6, PD8-15) and DAC1 (PA5)
    must = {(3, p) for p in (2, 3, 4, 5, 6) + tuple(range(8, 16))} | {(0, 5), (4, 5), (1, 4), (1, 5)} | \
           {(0, 1), (2, 7), (3, 1), (3, 7)}      # BT power PA1, the SCT straps PC7/PD1/PD7 (sct_reset_stock)
    if own is not None and not must <= own:
        bad.append("mon.h: pin_ctl_owned() no longer covers %s — a probe/ledscan would drive the SCT HPI bus or DAC1 "
                   "" % ", ".join("P%s%d" % ("ABCDEFG"[a], b) for a, b in sorted(must - own)))
    # the console pin commands consult the same list: `p` and `gpio` re-configure, `s`/`c` drive
    cs = strip(files.get("cmd_sys.inc.c", ""))
    for fn_re, pred, what in ((r"static void cmd_gpio\(char \*argv\[\]\)\s*\{", "pin_no_reconfig(", "gpio i"),
                              # `gpio o|a` DRIVE the pin: PA0 driven high reads as power-OFF
                              (r"static void cmd_gpio\(char \*argv\[\]\)\s*\{", "pin_probe_drive_forbidden(", "gpio o|a"),
                              (r"static void cmd_pread\(char \*argv\[\]\)\s*\{", "pin_no_reconfig(", "p"),
                              (r"static void cmd_drive\(char \*argv\[\], int on\)\s*\{", "pin_probe_drive_forbidden(", "s/c")):
        bb = body(cs, fn_re)
        if bb is None or pred not in bb:
            bad.append("cmd_sys.inc.c: `%s` does not consult %s) — the console can re-configure/drive an owned pin "
                       "(`p E 5` once made the PA enable a pulled-up input)" % (what, pred))
    # the CACHED-set-up pins (configured once behind a latch: NAND, GPS/BT UARTs, encoder, keypad, LCD bus, the SCT
    # handshake) are in the forbidden list, and every re-configuring probe consults pin_no_reconfig
    mh = strip(files.get("mon.h", ""))
    cb = body(mh, r"static inline int pin_cached_init\(int port, int pin\)\{")
    cached = set()
    for port, expr in re.findall(r"case\s*(\d)\s*:\s*return\s*([^;]+);", cb or ""):
        py = expr.replace("||", " or ").replace("&&", " and ")
        for pin in range(16):
            if eval(py, {}, {"pin": pin}): cached.add((int(port), pin))
    need_c = {(0, 2), (0, 3), (0, 15), (1, 1), (1, 2), (1, 14), (1, 15), (2, 5), (2, 8), (2, 9), (2, 10), (2, 11), (2, 12)} | \
             {(4, p) for p in range(7, 15)} | {(1, p) for p in (10, 11, 12, 13)}   # the LCD's DC/RST/CS/WR
    if not need_c <= cached:
        bad.append("mon.h: pin_cached_init() no longer covers %s — a probe breaks that subsystem until reboot"
                   % ", ".join("P%s%d" % ("ABCDEFG"[a], b) for a, b in sorted(need_c - cached)))
    nr = body(mh, r"static inline int pin_no_reconfig\(int port, int pin\)\{") or ""
    fb = body(mh, r"static inline int pin_probe_drive_forbidden\(int port, int pin\)\{") or ""
    if "pin_cached_init(" not in nr or "pin_ctl_owned(" not in nr or "pin_no_reconfig(" not in fb:
        bad.append("mon.h: pin_no_reconfig must be owned||cached and pin_probe_drive_forbidden must include it")
    pn = strip(files.get("panel.inc.c", ""))
    if pn.count("pin_no_reconfig(") < 3:
        bad.append("panel.inc.c: keymon, keys map and btns' PC10-15 walk must each consult pin_no_reconfig() — they "
                   "re-configured the BT UART and the SCT handshake line")
    led = body(strip(files.get("cmd_sys.inc.c", "")), r"static void cmd_ledscan\(int argc, char \*argv\[\]\)\s*\{")
    if led is None or "pin_probe_drive_forbidden(" not in led:
        bad.append("cmd_sys.inc.c: cmd_ledscan's pin walk must consult pin_probe_drive_forbidden()")
    # (5) a rail cut is an SCT reset
    for fn, src in files.items():
        st = strip(src)
        for m in re.finditer(r"\bpin_rf_power\(\s*0\s*\)", st):
            fstart = max(st.rfind("\nstatic ", 0, m.start()), 0)
            nxt = st.find("\nstatic ", m.end()); fbody = st[fstart: nxt if nxt > 0 else len(st)]
            if fn.endswith(".h"): continue                      # the HAL definition itself
            if "sct_new_lifetime(" not in fbody:
                bad.append("%s:~%d cuts the RF rail (pin_rf_power(0)) without sct_new_lifetime() — the SCT is reset "
                           "behind the engine's back" % (fn, st.count("\n", 0, m.start()) + 1))
    sw = body(strip(files.get("adc.inc.c", "")), r"static void cmd_adcsweep\(int argc, char \*argv\[\]\)\{")
    if sw is None:
        bad.append("adc.inc.c: cmd_adcsweep not found")
    else:
        if "pin_no_reconfig(" not in sw:
            bad.append("adc.inc.c: cmd_adcsweep re-modes ADC pins without consulting pin_no_reconfig()")
        for reg in ("0x40010800u", "0x40010C00u", "0x40011000u"):
            if not re.search(r"REG\(\s*%s\s*\)\s*=\s*crl_" % reg, sw):
                bad.append("adc.inc.c: cmd_adcsweep does not restore GPIO CRL %s" % reg)
    # (6) an IRQ-off window puts PRIMASK BACK (mon_irq_save/restore), it does not force interrupts on: a bare `cpsie i`
    # inside a caller's own window (a flash store from the v3 key path, a queue put from an ISR) re-enables them under
    # it. Allowed only where enabling is the point: the kernel's scheduler/mutex/start and main.c's boot/fault paths.
    # Every spelling, in headers too: `asm`/`__asm`/`__asm__`, `volatile`/`__volatile__` or none, "cpsie i" / "cpsie
    # if", and the CMSIS `__enable_irq()`.
    for fn, src in files.items():
        if fn in ("kernel.inc.c", "main.c"): continue
        st = strip(src)
        # and the spellings that force PRIMASK to 0 without a cpsie: an upper-case CPSIE, a restore of a LITERAL zero
        # (mon_irq_restore(0), __set_PRIMASK(0)), and an `msr primask` fed a constant 0
        _z = r'\s*(?:\(\s*\w+\s*\)\s*)?0(?:[xX]0*)?[uUlL]*\s*\)'
        for m in re.finditer(r'(?i:\b(?:__asm__|__asm|asm)\s*(?:volatile|__volatile__)?\s*\(\s*"\s*cpsie\s+i)|\b__enable_irq\s*\('
                             r'|\b(?:mon_irq_restore|__set_PRIMASK)\s*\(' + _z +
                             r'|(?i:msr\s+primask)[^;]*?::\s*"r"\s*\(' + _z, st):
            bad.append("%s:~%d a bare `cpsie i` forces interrupts on — use mon_irq_save()/mon_irq_restore()"
                       % (fn, st.count("\n", 0, m.start()) + 1))
    # (7) every call of a RAM-resident flash routine runs inside an IRQ-off window (its contract). Exempt:
    # mcuflash.inc.c (the routines themselves) and main.c (the boot-time HYBRID probes, which run before the scheduler
    # with IRQs off and `cpsie i` after).
    for fn, src in files.items():
        if fn in ("mcuflash.inc.c", "main.c") or fn.endswith("host.c"): continue
        st = strip(src)
        for m in re.finditer(r'\bramfunc_flash_\w+\s*\(', st):
            if re.match(r'\bramfunc_flash_\w+\s*\(\s*(?:uint32_t|const|void|int)\b', st[m.start():]): continue   # a declaration
            pre = st[max(0, m.start() - 400):m.start()]
            i_save = pre.rfind("mon_irq_save(")
            if i_save < 0 or "mon_irq_restore(" in pre[i_save:]:
                bad.append("%s:~%d calls %s with interrupts ON — the RAM flash routines are called inside mon_irq_save()/"
                           "mon_irq_restore()" % (fn, st.count("\n", 0, m.start()) + 1, m.group(0).rstrip("( ")))
    return bad


def load():
    return {os.path.basename(p): open(p).read() for p in fwsrc.glob("*.inc.c") + fwsrc.glob("*.c") + fwsrc.glob("*.h")}


def selftest():
    f = load()
    from gateproof import code_mutant as cm        # code-anchored mutants (comments never anchor an injection)

    def cm2(fn, *steps):
        """(whole text of fn, the mutant after each code-anchored (rx, repl, kw) step in turn)."""
        t = f[fn]
        for rx, repl, kw in steps:
            t = cm(t, rx, repl, **kw)
        return f[fn], t
    if check(f):
        print("check_gpio_rmw selftest: the tree itself fails"); return 1
    muts = [
        ("cfg_in_pu back to ODR |=", "panel.inc.c", "*(volatile uint32_t*)(base+0x10u)=(1u<<pin);",
         "*(volatile uint32_t*)(base+0x0Cu)|=(1u<<pin);"),
        ("a REG(GPIOE ODR) &= anywhere", "rf.inc.c", "static void rf_tbst_gpio3(int hi){",
         "static void rf_tbst_x(void){ REG(0x4001180Cu) &= ~1u; }\nstatic void rf_tbst_gpio3(int hi){"),
        ("cfg_out unguarded RMW", "panel.inc.c",
         "        uint32_t pm = mon_irq_save();\n        *cr=(*cr&~(0xFu<<sh))|(0x3u<<sh);\n        mon_irq_restore(pm);",
         "        *cr=(*cr&~(0xFu<<sh))|(0x3u<<sh);"),
        ("rf_sda_in unguarded RMW", "rf.inc.c",
         "uint32_t pm = mon_irq_save(); RFB_CRL = (RFB_CRL & ~0xF0000u) | 0x80000u; mon_irq_restore(pm);",
         "RFB_CRL = (RFB_CRL & ~0xF0000u) | 0x80000u;"),
        ("usb_audio_route clears PE5 again", "audio.inc.c", "    uint32_t all = (1u<<3)|(1u<<4);",
         "    uint32_t all = (1u<<3)|(1u<<4)|(1u<<5);"),
        ("ampcfg admits PE5 again", "audio.inc.c", "g_amp_on_pins = v & ((1u<<3)|(1u<<4)); }",
         "g_amp_on_pins = v & ((1u<<3)|(1u<<4)|(1u<<5)); }"),
        ("keymon probes PE5 again", "panel.inc.c", "{3,0},{4,1},{4,15} };",
         "{3,0},{4,1},{4,5},{4,15} };"),
        ("keymon probes the BT power PA1 again", "panel.inc.c", "        {0,0},{0,15},{1,9},",
         "        {0,0},{0,1},{0,15},{1,9},"),
        ("btns pulls up the SCT strap PD7 again", "panel.inc.c",
         *cm2("panel.inc.c", (r"for\(int c=10;c<=15;c\+\+\) if\(!pin_no_reconfig\(2,c\)\) cfg_in_pu\(2,c\);\s*(?P<x>)static const struct", "cfg_in_pu(3,7); ", {}))),
        ("btns pulls up PB6 again", "panel.inc.c", "    cfg_in_pu(0,10);                                    /* PA10",
         "    cfg_in_pu(1,6); cfg_in_pu(0,10);                                    /* PA10"),
        ("ledscan bypasses the drive list", "cmd_sys.inc.c", "if (pin_probe_drive_forbidden(port, (int)pin)) {",
         "if (port==4 && pin==5) {"),
        ("a cpsie spelled `asm volatile`", "rtc_hop.inc.c", None, "\nstatic void zz_g71a(void){ asm volatile(\"cpsie i\"); }\n"),
        ("__enable_irq()", "rtc_hop.inc.c", None, "\nstatic void zz_g71b(void){ __enable_irq(); }\n"),
        ("a cpsie in a header", "mon.h", None, "\nstatic inline void zz_g71c(void){ __asm__ __volatile__ (\"cpsie i\"); }\n"),
        ("bank1test writes flash with interrupts on", "dfu.inc.c",
         "        { uint32_t ipm = mon_irq_save(); wdt_kick_now();\n          ramfunc_flash_wrblock(ba,", "        { wdt_kick_now();\n          ramfunc_flash_wrblock(ba,"),
        ("an upper-case CPSIE", "rtc_hop.inc.c", None, "\nstatic void zz_g87a(void){ __asm__ volatile(\"CPSIE I\"); }\n"),
        ("a restore of a literal zero", "rtc_hop.inc.c", None, "\nstatic void zz_g87b(void){ mon_irq_restore(0u); }\n"),
        ("msr primask fed a constant 0", "rtc_hop.inc.c", None,
         "\nstatic void zz_g87c(void){ __asm__ volatile(\"msr primask, %0\" :: \"r\"(0) : \"memory\"); }\n"),
        ("__set_PRIMASK(0)", "rtc_hop.inc.c", None, "\nstatic void zz_g87d(void){ __set_PRIMASK((uint32_t)0); }\n"),
        ("a flash store forces interrupts on again", "v3lease_store.inc.c",
         *cm2("v3lease_store.inc.c",
              (r"(?P<x>\{ uint32_t ipm = mon_irq_save\(\);)\s*ramfunc_flash_erase1\(a\);", '__asm__ volatile("cpsid i");', {}),
              (r"ramfunc_flash_erase1\(a\);\s*(?P<x>mon_irq_restore\(ipm\); \})", '__asm__ volatile("cpsie i");', {}))),
        ("adcsweep forgets the new lifetime", "adc.inc.c", '    sct_new_lifetime("adcsweep rail cycle");\n', ""),
        ("adcsweep re-modes owned pins", "adc.inc.c", "adc_ch_pin(ch,&po,&pi) && pin_no_reconfig(po,pi)",
         "adc_ch_pin(ch,&po,&pi) && 0"),
        ("adcsweep leaves GPIOC re-moded", "adc.inc.c", "REG(0x40011000u) = crl_c;", ""),
        ("gpio_cfg unguarded RMW", "mon.h",
         "{ uint32_t pm = mon_irq_save(); *cr = (*cr & ~(0xFu << s)) | (cfg4 << s); mon_irq_restore(pm); }",
         "{ *cr = (*cr & ~(0xFu << s)) | (cfg4 << s); }"),
        ("i2c_pins_init unguarded RMW", "audio.inc.c",
         "{ uint32_t pm = mon_irq_save(); I2CB_CRL = (I2CB_CRL & ~mk) | od; mon_irq_restore(pm); }",
         "{ I2CB_CRL = (I2CB_CRL & ~mk) | od; }"),
        ("cfg_in_pd unguarded RMW", "panel.inc.c",
         "{ uint32_t pm = mon_irq_save(); *cr=(*cr&~(0xFu<<sh))|(0x8u<<sh); mon_irq_restore(pm); }",
         "{ *cr=(*cr&~(0xFu<<sh))|(0x8u<<sh); }"),
        ("rda_status without g_i2c", "audio.inc.c",
         *cm2("audio.inc.c", (r"(?P<x>k_mutex_lock\(&g_i2c\);)\s*i2c_pins_init\(\);\s*i2c_start\(\);", "", {"scope": r"static int rda_status\s*\("}))),
        ("dev20 write without g_i2c", "audio.inc.c",
         "    k_mutex_lock(&g_i2c); i2c_pins_init();", "    i2c_pins_init();"),
        # the five shapes rule 6b must refuse
        ("rf_cfg_out unmasked again", "rf.inc.c",
         *cm2("rf.inc.c", (r"uint32_t pm = mon_irq_save\(\);", "", {"scope": r"static void rf_cfg_out\s*\("}),
              (r"mon_irq_restore\(pm\);", "", {"scope": r"static void rf_cfg_out\s*\("}))),
        ("the PC4 raw CR RMW comes back", "audio.inc.c",
         "    gpio_cfg(2,4,CFG_OUT_PP); pin_pc4_rx_frontend(1); /* PC4 RX front-end ON",
         "    REG(0x40011000u)=(REG(0x40011000u)&~(0xFu<<16))|(0x3u<<16); pin_pc4_rx_frontend(1); /* PC4 RX front-end ON"),
        ("cmd_i2cw drops its final unlock (no return)", "audio.inc.c",
         "    i2c_stop();\n    k_mutex_unlock(&g_i2c);\n    puts_(\"i2cw 0x\");", "    i2c_stop();\n    puts_(\"i2cw 0x\");"),
        ("cmd_i2crd's last unlock dropped", "audio.inc.c",
         "    i2c_stop(); k_mutex_unlock(&g_i2c);\n    puts_(\"  0x\");", "    i2c_stop();\n    puts_(\"  0x\");"),
        ("a return out of the locked scan", "audio.inc.c",
         "        if(ack==0) ackmap[a>>3] |= (uint8_t)(1u<<(a&7u));",
         "        if(ack>1) return;\n        if(ack==0) ackmap[a>>3] |= (uint8_t)(1u<<(a&7u));"),
        ("a per-probe lock with a break out of it", "audio.inc.c",
         "        i2c_pins_init(); i2c_start(); int ack=i2c_wrbyte((uint8_t)(a<<1)); i2c_stop();\n",
         "        k_mutex_lock(&g_i2c); i2c_pins_init(); i2c_start(); int ack=i2c_wrbyte((uint8_t)(a<<1)); i2c_stop(); if(ack>1) break; k_mutex_unlock(&g_i2c);\n"),
        ("the scan swaps the pin order outside g_i2c", "audio.inc.c",
         "    k_mutex_lock(&g_i2c);\n    uint32_t keep_scl = g_i2c_scl, keep_sda = g_i2c_sda;\n    g_i2c_scl = scl; g_i2c_sda = sda;",
         "    uint32_t keep_scl = g_i2c_scl, keep_sda = g_i2c_sda;\n    g_i2c_scl = scl; g_i2c_sda = sda;\n    k_mutex_lock(&g_i2c);"),
        ("an if/else that unlocks on one arm only", "audio.inc.c",
         "    if(a3){ i2c_stop(); k_mutex_unlock(&g_i2c); puts_(\"  no ACK on read-addr\\n\"); return; }",
         "    if(!a3){ i2c_stop(); k_mutex_unlock(&g_i2c); } else { i2c_stop(); puts_(\"  no ACK on read-addr\\n\"); return; }\n    k_mutex_lock(&g_i2c);"),
        ("an if/else whose arms disagree (both fall through)", "audio.inc.c",
         "    i2c_stop();\n    k_mutex_unlock(&g_i2c);\n    puts_(\"i2cw 0x\");",
         "    i2c_stop();\n    if(nak){ k_mutex_unlock(&g_i2c); } else { nak=0; }\n    puts_(\"i2cw 0x\");"),
        ("a one-line conditional lock", "audio.inc.c",
         *cm2("audio.inc.c", (r"k_mutex_lock\(&g_i2c\);", "if(nb) k_mutex_lock(&g_i2c);", {"scope": r"static void cmd_i2cw\s*\("}))),
        ("a two-line signature hides an unlocked START", "audio.inc.c",
         "static void cmd_i2cw(int argc, char *argv[]){",
         "static void\nzz_unlocked(void){ i2c_start(); }\nstatic void cmd_i2cw(int argc, char *argv[]){"),
        ("an unlocked START in another unit", "misc_cmds.inc.c", None,
         "\nstatic void zz_far_i2c(void){ i2c_pins_init(); i2c_start(); }\n"),
        # an if-block with NO else that takes (or drops) the lock
        ("an ODR RMW written long-hand", "misc_cmds.inc.c", None,
         "\nstatic void zz_g3(void){ GPIOA_ODR = GPIOA_ODR | (1u<<3); }\n"),
        ("an ODR RMW at base+12u", "misc_cmds.inc.c", None,
         "\nstatic void zz_g3b(uint32_t base){ *(volatile uint32_t*)(base+12u) |= 1u; }\n"),
        ("a CR RMW whose two sides are spelled differently", "misc_cmds.inc.c", None,
         "\nstatic void zz_g2(void){ REG(0x40010C04u) = REG(0x40010C04) | (3u << 4); }\n"),
        ("an if with no else takes the lock", "misc_cmds.inc.c", None,
         "\nstatic void zz_g1(int x){ if(x){ k_mutex_lock(&g_i2c); } i2c_start(); i2c_stop(); k_mutex_unlock(&g_i2c); }\n"),
        ("an if with no else drops the lock (nested in a block)", "misc_cmds.inc.c", None,
         "\nstatic void zz_g1b(int x){ k_mutex_lock(&g_i2c); { if(x){ k_mutex_unlock(&g_i2c); } } i2c_stop(); k_mutex_unlock(&g_i2c); }\n"),
        ("a STOP outside g_i2c", "misc_cmds.inc.c", None, "\nstatic void zz_far_stop(void){ i2c_stop(); }\n"),
        ("a byte written outside g_i2c", "misc_cmds.inc.c", None,
         "\nstatic void zz_far_byte(void){ (void)i2c_wrbyte(0x5Au); (void)i2c_rdbyte(1); i2c_bus_clear(); }\n"),
        ("cmd_i2crd early return keeps g_i2c", "audio.inc.c",
         "if(a1||a2){ i2c_stop(); k_mutex_unlock(&g_i2c); puts_(", "if(a1||a2){ i2c_stop(); puts_("),
        ("lock taken after the START", "audio.inc.c",
         *cm2("audio.inc.c", (r"(?P<x>k_mutex_lock\(&g_i2c\);)\s*i2c_pins_init\(\);\s*i2c_start\(\);", "", {"scope": r"static int rda_status\s*\("}),
              (r"i2c_start\(\);", "i2c_start();\n    k_mutex_lock(&g_i2c);", {"scope": r"static int rda_status\s*\("}))),
        ("an outer pin init outside g_i2c", "audio.inc.c",
         "    g_fm_dmute = 0u;\n    g_fm_hw[0] = 0x80;", "    g_fm_dmute = 0u; i2c_pins_init();\n    g_fm_hw[0] = 0x80;"),
        ("the SCT HPI bus leaves the owned list", "mon.h",
         "    case 3: return pin>=1;", "    case 3: return pin==6;"),
        ("the LCD control lines leave the cached list", "mon.h",
         "    case 1: return pin==1 || pin==2 || (pin>=10 && pin<=15);", "    case 1: return pin==1 || pin==2 || pin==14 || pin==15;"),
        ("DAC1 leaves the owned list", "mon.h", "    case 0: return pin==1 || (pin>=4 && pin<=8) ||", "    case 0: return pin==1 || pin==4 || (pin>=6 && pin<=8) ||"),
        ("`p` re-configures an owned pin", "cmd_sys.inc.c",
         *cm2("cmd_sys.inc.c", (r"(?P<x>if\(pin_no_reconfig\(port,\(int\)pin\)\)\{)\s*puts_\(\"P\"\);", "if(0){", {}))),
        ("`gpio i` re-configures an owned pin", "cmd_sys.inc.c", "if(m=='i' ? pin_no_reconfig(port,(int)pin) :",
         "if(m=='i' ? 0 :"),
        ("PC12 (SCT handshake) leaves the cached list", "mon.h",
         "    case 2: return pin==5 || (pin>=8 && pin<=12);", "    case 2: return pin==5 || (pin>=8 && pin<=11);"),
        ("the drive list forgets the cached pins", "mon.h",
         "    return pin_no_reconfig(port, pin) || (port==0", "    return pin_ctl_owned(port, pin) || (port==0"),
        ("btns re-configures the BT UART again", "panel.inc.c",
         "if(!pin_no_reconfig(2,c)) cfg_in_pu(2,c);", "cfg_in_pu(2,c);"),
        ("`gpio o` drives PA0 (power detent)", "cmd_sys.inc.c", ": pin_probe_drive_forbidden(port,(int)pin)){",
         ": pin_ctl_owned(port,(int)pin)){"),
        ("`s`/`c` drive a forbidden pin", "cmd_sys.inc.c", "    if(pin_probe_drive_forbidden(port,(int)pin) && !(port==4",
         "    if(0 && !(port==4"),
        ("a named ODR macro RMW (HPI data bus)", "sct.inc.c", "GD_BSRR = 0xFF00u; GD_CRH = 0x88888888u;",
         "GD_ODR |= 0xFF00u; GD_CRH = 0x88888888u;"),
        ("PA15 pull-up back to ODR |=", "flash.inc.c", "    REG(0x40010810u) = (1u<<15);", "    GPIOA_ODR |= (1u<<15);"),
        # the raw CR forms a literal-spelling rule cannot see
        ("hpi_ensure's GD_CRL write unmasked (named macro)", "sct.inc.c",
         *cm2("sct.inc.c", (r"(?P<x>\{ uint32_t pm = mon_irq_save\(\);)\s*GD_CRL = \(GD_CRL", "{ uint32_t pm = 0;", {}))),
        ("adc_read_ch back to a raw `&=`", "panel.inc.c", "    if(ch>=10 && ch<=12) gpio_cfg(2, ch-10, 0u);",
         "    if(ch>=10 && ch<=12){ rcu_gpio_on(2); REG(0x40011000u) &= ~(0xFu<<(4u*(ch-10))); }"),
        ("rf_trim_init's GPIOA_CRL RMW back", "rf.inc.c", "    gpio_cfg(0, 6, 0xBu);",
         "    GPIOA_CRL = (GPIOA_CRL & ~(0xFu<<24)) | (0xBu<<24);"),
        ("gpio_cfg restores BEFORE its RMW", "mon.h",
         "uint32_t pm = mon_irq_save(); *cr = (*cr & ~(0xFu << s))", "uint32_t pm = mon_irq_save(); mon_irq_restore(pm); *cr = (*cr & ~(0xFu << s))"),
        ("keymon's *cr loop RMW back", "panel.inc.c", "        gpio_cfg(CP[i][0], CP[i][1], 0x8u);",
         "        { volatile uint32_t*cr=(volatile uint32_t*)(base+((CP[i][1]<8)?0:4)); int sh=(CP[i][1]&7)*4; *cr=(*cr&~(0xFu<<sh))|(0x8u<<sh); }"),
        ("lock stamps g_bus for every mutex", "kernel.inc.c", "if(fresh && m == &g_bus){", "if(fresh){"),
        ("unlock times every mutex as g_bus", "kernel.inc.c",
         "uint32_t h = (m == &g_bus) ? (uint32_t)(g_boot_ms - g_bus_t0) : 0u;", "uint32_t h = (uint32_t)(g_boot_ms - g_bus_t0);"),
    ]
    bad = 0
    # positive control: an if-block that balances its own lock (no else needed) is NOT a conditional lock
    g1ok = "{ if(x){ k_mutex_lock(&g_i2c); i2c_start(); i2c_stop(); k_mutex_unlock(&g_i2c); } }"
    if i2c_bracket_faults(g1ok):
        print("  ...an if with no else that balances its own lock -> *** FALSE POSITIVE ***: %s" % i2c_bracket_faults(g1ok))
        bad += 1
    else:
        print("  ...an if with no else that balances its own lock -> correctly allowed")
    for name, fn, a, b in muts:
        g = dict(f)
        if a is None:                                  # None = append b to the unit (a new function elsewhere)
            g[fn] = g[fn] + b
        elif a not in g[fn]:
            print("  %-40s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        else:
            g[fn] = g[fn].replace(a, b, 1)
        ok = bool(check(g))
        print("  %-40s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    print("check_gpio_rmw selftest: %s" % ("PASS (%d mutants caught)" % len(muts) if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    b = check(load())
    for x in b:
        print("  " + x)
    print("check_gpio_rmw: %s" % ("PASS — no GPIO ODR read-modify-write; PE5 never an audio pin" if not b else "FAIL"))
    sys.exit(1 if b else 0)

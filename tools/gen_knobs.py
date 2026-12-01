#!/usr/bin/env python3
"""gen_knobs.py — generate firmware/monitor/src/console/knobs_gen.h: the registry behind `knobs`.

WHY
---
The monitor has hundreds of file-scope globals, most of them written from command handlers, and no other way to
snapshot, diff or reset that state. So the bench rule —

    "KNOB STATE PERSISTS across runs — set EVERY relevant knob in EVERY arm, not just the varied one"

— would be enforced by memory alone. A forgotten knob does not fail loudly; it silently voids the arm, which is the
most expensive failure mode a bench has.

`knobs` answers "what state am I actually in?" in one line: it prints only the knobs that DIFFER
from their power-on value.

THE CONTRACT — "every line is something you changed since boot" — HOLDS BY MEASUREMENT, NOT INFERENCE. On hardware a
fresh boot first showed 8 of 301 differing, and three mechanisms take it to 0:

    8/301  -> exclude STATISTICS by mechanism (below)                          -> 4/294
    4/294  -> knobs.inc.c BOOT SNAPSHOT: diff against post-init values, not
              against `dflt`, which is only the C initialiser and can never be
              right for PER-UNIT values (g_trim_dac1 = this radio's NAND cal)   -> 2/294
    2/294  -> exclude the two globals a poll/paint path RE-DERIVES forever
              (DERIVED, below)                                                  -> 0/292

`knobs boot` shows what boot init itself wrote, so the snapshot moves that information rather than
destroying it.

WHY GENERATED RATHER THAN HAND-WRITTEN
--------------------------------------
A hand-kept table of 250+ entries goes stale (like a comment restating stack sizes that no longer match the arrays). A
generated table cannot drift — `make knobs` regenerates it and a host test fails if the checked-in copy is out of
date.

THE HEURISTIC, AND ITS LIMITS
-----------------------------
A knob is a file-scope scalar with a literal initialiser that is ASSIGNED near parsed operator input
(`parse_num` / `parse_dec` / `argv[...]`) inside a command handler. That is deliberately a
recall-first rule: a missing knob is a silent bench void, whereas an extra one merely shows up in a
listing you are reading anyway.

Note: It is a HEURISTIC over C text, not a compiler. It will include some state variables and miss knobs
  set through indirection. Two consequences are handled explicitly:
   * `knobs` / `knobs all` are READ-ONLY, so an over-inclusive registry is harmless there.
   * `knobs reset` is the only writer, and it SKIPS a denylist of variables that mirror hardware
     state (frequency, mode, warm flags, ...) — restoring those in software while the radio is still
     tuned would desync the shadow from the hardware. Skipped entries are printed, not hidden.

STATISTICS ARE EXCLUDED — the one place recall-first is WRONG
-------------------------------------------------------------
A counter is nonzero after any traffic at all, so it sits on the diff FOREVER. That is not a harmless
extra line: the instrument's entire value is "every line is something you changed", and permanent
noise teaches the operator to skim past the list — destroying the knob-void rule it exists to enforce.
An over-inclusive registry is harmless only for entries that are USUALLY at their default.

    STATISTIC := incremented somewhere, NEVER assigned a non-zero value, and NONE of its increment
                 sites are inside a command handler.

The last clause is load-bearing (measured). The obvious rule ("incremented and only ever assigned 0") drops 17 globals
— and three of them are operator state, not statistics: `g_hopset_n` grows via `hop add` and is the ONLY scalar trace
that a hop set is loaded (the g_hopset[] array is not a scalar and can never be registered), plus
g_hop_ctr/g_voice_fidx. Requiring the increments to live OUTSIDE command handlers separates "the running firmware
counted something" from "the operator added something", and drops 14 with those three correctly retained.

MULTI-DECLARATOR LINES
----------------------
The declaration regex is anchored with `(?:^|;)`, not `^`: on a line like
    static uint32_t g_bl_ms=0; static uint8_t g_bl_on=1; static uint32_t g_bl_timeout_ms=0u;
`^` sees only the FIRST declarator, silently hiding 13 globals — including g_bl_timeout_ms, the backlight-idle knob
`bl <sec>` sets. Same class as a macro initialiser, a `_ms`/`_on` suffix rule, and a proximity window over raw text: a
named inventory UNDERCOUNTS — grep the mechanism, then count what it found.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
OUT  = fwsrc.path("knobs_gen.h")

# Variables that MIRROR HARDWARE STATE. Safe to display, never to reset in software: the radio would
# still be tuned/keyed/warm while the shadow said otherwise.
RESET_DENY = {
    "g_cur_khz", "g_mode", "g_sct_warm", "g_tx_active", "g_rf_ready", "g_hpi_ready",
    "g_cal_ok", "g_cal_valid", "g_io_usb", "g_console_ready", "g_proto", "g_wdt_on",
    "g_keydown_armed", "g_hw_tot_start", "g_stack_top", "g_stack_base", "g_chan_idx",
    # g_trim_dac1 is loaded at boot from THIS radio's per-unit NAND cal (measured 1500 on one radio), so its C
    # initialiser 0 is NOT its power-on value. `knobs reset` would zero the shadow while DAC1/PA5 stayed driven at the
    # cal value — a shadow that lies about hardware, precisely the hazard this denylist exists to prevent.
    "g_trim_dac1",
    # the SCT FAULT TAPE is ARMED AT BOOT (tape_arm_fault, main.c), so its C initialisers (off) are not its power-on
    # state — `knobs reset` would silently DISARM the boot fault capture.
    "g_tape_on", "g_tape_ftrig", "g_tape_wrap", "g_tape_frozen_by", "g_tape_ftail", "g_tape_fault_code",
}
# CONTINUOUSLY RE-DERIVED by a poll/paint path — measured, then read. After the boot snapshot a fresh boot still shows
# 2 of 294 changed, because these are written AFTER boot by code that runs forever, so they are permanently on the
# diff and carry no operator intent. Same corrosive effect as the counters, different mechanism (assigned, not
# incremented).
#
# Note: THIS IS A HAND LIST, WHICH THIS GENERATOR EXISTS TO AVOID — justified only because it is tiny,
#   each entry states WHY from reading its writer, and a speculative regex ("assigned outside a
#   command handler") would fail in the DANGEROUS direction: plenty of real knobs are also written
#   by state machines, and a dropped knob is a silent bench void.
#
# SAFE BECAUSE THE OPERATOR-INTENT SIBLING SURVIVES IN BOTH CASES — the thing you actually set is
#   still registered, only the derived mirror of it is dropped:
#     g_vol_last_pct  -> hw_volume_poll() tracks the PHYSICAL volume pot via ADC (engine.inc.c).
#                        Operator intent lives in g_vol_manual ("1 = `vol <n>` override"), retained.
#     g_dash_chrome   -> LCD redraw latch, set on the first dashboard paint.
#                        Operator intent lives in g_dash_idle (`dash on|off`), retained.
DERIVED = {"g_vol_last_pct", "g_dash_chrome"}

# Clearly counters/latches, not operator settings. `_ms` and `_on` are NOT here: they are common
# knob suffixes too (g_hw_tot_ms, g_enc_on) and excluding them dropped real knobs.
STATE_SUFFIX = re.compile(r"_(tick|ticks|cnt|count|idx|last|start|dirty|seen|len|pos|head|tail|"
                          r"acc|sum|peak|warned|tripped|killing|alive|seq|nvals|npkts)$")

def sources():
    fs = [f for f in fwsrc.names() if f.endswith(".inc.c")]
    return fs + ["main.c"]

def scan():
    # Note: The initialiser is captured as TEXT and emitted verbatim into the generated header, so the C compiler
    # resolves it. Parsing it into an int here would reject `= HW_TX_TOT_MS` (a macro) and silently drop g_hw_tot_ms — a
    # TX-safety knob — from the registry. Accept any simple constant expression: no call, no brace, no comma.
    # Note: ANCHOR IS `(?:^|;)`, NOT `^` — see MULTI-DECLARATOR LINES above.
    decl  = re.compile(r'(?:^|;)\s*(?:static\s+)?(?:volatile\s+)?(u?int(?:8|16|32)_t|int|char|unsigned)\s+'
                       r'(g_[a-z0-9_]+)\s*=\s*([^;(){},]+);', re.M)
    decl0 = re.compile(r'(?:^|;)\s*(?:static\s+)?(?:volatile\s+)?(u?int(?:8|16|32)_t|int)\s+(g_[a-z0-9_]+)\s*;', re.M)
    cands, bodies, whole = {}, [], []
    for f in sources():
        s = open(fwsrc.path(f), errors="replace").read()
        whole.append(s)
        for m in decl.finditer(s):  cands[m.group(2)] = (f, m.group(1), m.group(3).strip())
        for m in decl0.finditer(s): cands.setdefault(m.group(2), (f, m.group(1), "0"))
        # command handlers, plus dispatch() which handles `proto`/`ptt`/`vol` inline
        for m in re.finditer(r'\n(?:static\s+)?\w[\w \*]*\b(cmd_\w+|dispatch)\s*\([^;]*?\)\s*\{', s):
            st = m.end(); d = 1; i = st
            while i < len(s) and d > 0:
                if s[i] == '{': d += 1
                elif s[i] == '}': d -= 1
                i += 1
            bodies.append(s[st:i])
    # Note: STRIP COMMENTS BEFORE THE PROXIMITY SCAN. This tree comments heavily — a TX-SAFETY knob can sit ~470 chars
    # after its parse_dec purely because a rationale block sits between them, so a raw-text window silently drops it.
    # Distance must be measured in CODE.
    def decomment(t):
        t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
        return re.sub(r'//[^\n]*', ' ', t)
    allcmd = decomment("\n".join(bodies))
    allsrc = decomment("\n".join(whole))      # whole firmware, for the statistic test

    def n_inc(n, t):                          # increment/decrement sites of `n` in text `t`
        e = re.escape(n)
        return (len(re.findall(r'\b' + e + r'\s*(?:\+\+|--|\+=|-=)', t)) +
                len(re.findall(r'(?:\+\+|--)\s*' + e + r'\b', t)))
    def assigns_nonzero(n, t):                # a PLAIN `n = <expr>` (not ==, +=, <=, ...) with expr != 0
        e = re.escape(n)
        return any(m.group(1).strip() != "0" for m in
                   re.finditer(r'\b' + e + r'\s*(?<![+\-*/%&|^<>!=])=(?!=)\s*([^;]+);', t))
    def is_statistic(n):
        return n_inc(n, allsrc) > 0 and not assigns_nonzero(n, allsrc) and n_inc(n, allcmd) == 0

    knobs = {}
    for n, v in cands.items():
        if STATE_SUFFIX.search(n): continue
        if n in DERIVED: continue          # re-derived by a poll/paint path: permanent noise
        if is_statistic(n): continue          # counter: permanently on the diff, so pure noise
        for m in re.finditer(r'\b' + re.escape(n) + r'\s*=[^=]', allcmd):
            w = allcmd[max(0, m.start() - 320): m.start() + 160]
            if re.search(r'parse_num|parse_dec|argv\[', w):
                knobs[n] = v; break
    return knobs

SIZEOF = {"uint8_t": 1, "char": 1, "uint16_t": 2, "uint32_t": 4, "int": 4, "unsigned": 4,
          "int8_t": 1, "int16_t": 2, "int32_t": 4}

def main(argv):
    knobs = scan()
    lines = []
    lines.append("/* knobs_gen.h — GENERATED by tools/gen_knobs.py. DO NOT EDIT.")
    lines.append(" * Regenerate with `make knobs`; `make knobscheck` (and the host suite) fails if this is stale.")
    lines.append(" * See the generator's docstring for the heuristic and its limits. */")
    lines.append("#ifndef KNOBS_GEN_H")
    lines.append("#define KNOBS_GEN_H")
    lines.append("typedef struct { const char *name; void *p; unsigned char size; unsigned char noreset; uint32_t dflt; } knob_t;")
    lines.append(f"#define KNOB_COUNT {len(knobs)}")
    # the boot snapshot is stored at each knob's own width (knobs.inc.c), not 4 B each: 500 -> this
    lines.append(f"#define KNOB_BOOT_BYTES {sum(SIZEOF.get(knobs[n][1], 4) for n in knobs)}")
    lines.append("static const knob_t g_knobs[KNOB_COUNT] = {")
    for n in sorted(knobs):
        f, ty, dflt = knobs[n]
        sz = SIZEOF.get(ty, 4)
        nores = 1 if n in RESET_DENY else 0
        lines.append(f'    {{ "{n}", (void*)&{n}, {sz}, {nores}, (uint32_t)({dflt}) }},')
    lines.append("};")
    lines.append("#endif")
    text = "\n".join(lines) + "\n"
    if "--check" in argv:
        cur = open(OUT).read() if os.path.exists(OUT) else ""
        if cur != text:
            print("knobs_gen.h is STALE — run `make knobs`"); return 1
        print(f"knobs_gen.h up to date ({len(knobs)} knobs)"); return 0
    open(OUT, "w").write(text)
    print(f"knobs_gen.h: {len(knobs)} knobs ({sum(1 for n in knobs if n in RESET_DENY)} marked no-reset)")
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))

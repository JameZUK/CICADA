#!/usr/bin/env python3
"""check_keydown_caps — ONE duration constant, and the 5-min interlock is the ONLY hard limit (R-B2).

Independent caps fail quietly: a recipe raised to 45 s while `dmr2 tx` still caps its hold at 22 s keys for 22 s and is
scored as though it were 45 — which reads as ~35 % frame loss that does not exist. Several limits on several clocks,
none agreeing, is the shape this gate prevents:

    a hold clamp repeated at several sites;
    an `rf keydown` DEFAULT that bounds ACTUAL PA-on and trips FIRST;
    a `hw tot` DEFAULT on DWT_CYCCNT — WHICH WRAPS AT 35.79 s, so a TOT past the wrap cannot measure its own limit;
    an RX listen cap, on RX, which keys nothing.

So this gate checks that there is nothing left to layer: no hard limit anywhere in the firmware except the PA runaway
interlock (5 minutes), no maximum on RX, and the value a constant in a single place.

WHAT IT CHECKS
  1. MP_PA_INTERLOCK_S exists in monparse.h and PA_HOT_MAX_MS is derived from it THERE — one place;
  2. the retired macros are GONE, so a reintroduced second cap fails the build by name;
  3. no SECOND hard limit ships: `rf keydown` defaults to PA_HOT_MAX_MS and the TOT defaults to 0;
  4. the benchctl mirror matches, and its derived values are derived, not written out;
  5. no firmware or recipe file hardcodes a duration cap;
  6. the CRYPTO margin: the interlock must stay far below the end of the over's v3 IV space (2^12 superframes =
     1474.6 s, parsed from voice.inc.c), where the TX stops (and past which a carry would reuse the next over's
     keystream). This is why the interlock may not simply be removed — a PA-thermal constant is silently holding up a
     cipher property. 300 s leaves 4.9x;
  7. the ABSOLUTE value is pinned here (INTERLOCK_PIN_S): 1-6 are all RELATIVE and would pass unchanged if 300 became
     3000, so moving the PA runaway threshold takes a reviewed change to this gate as well as to monparse.h.

Prove it: check_keydown_caps.py --selftest
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = pathlib.Path(__file__).resolve().parents[1]
HDR  = pathlib.Path(fwsrc.path("monparse.h"))
BCTL = HERE / "bench/benchctl.py"
MON  = pathlib.Path(fwsrc.MON)
RECIPES = HERE / "bench/recipes"


def hdr_int(name, text):
    m = re.search(r"#define\s+%s\s+(\d+)u?" % name, text)
    if not m:
        print("check_keydown_caps: %s not found in monparse.h — the single source of truth is gone" % name)
        sys.exit(1)
    return int(m.group(1))


# ── crypto margin: an over must not be able to reach the end of its v3 IV space ───────────────────
# The limit is the v3 IV's superframe field: IV_sf = role<<31 | over<<12 | sf, so an over has 2^12 superframe IVs —
# read from voice.inc.c's v3_next_iv0 below, not written here. At its end voice_session.c STOPS (exhausted, zeros;
# crypto-core/test_sfc_wrap.c), so reaching it is a muted over, not keystream reuse; the margin still bounds that.
SUPERFRAME_MS = 360          # 18 AMBE sub-frames x 20 ms (voice_session.h)
MIN_MARGIN   = 4.0           # an over may use at most 1/4 of the IV space before it is a defect


def v3_sf_bits():
    """The superframe field width of the v3 IV, parsed from v3_next_iv0 (`(over & MASK) << N`)."""
    try:
        src = pathlib.Path(fwsrc.path("voice.inc.c")).read_text(encoding="utf-8")
    except OSError:
        return None
    m = re.search(r"\(\(over\s*&\s*0x[0-9A-Fa-f]+u?\)\s*<<\s*(\d+)\)", src)
    return int(m.group(1)) if m else None


def check_crypto_margin(keydown_max_s):
    """The PA interlock must stay far below the end of the over's v3 IV space."""
    bits = v3_sf_bits()
    if bits is None:
        return ["crypto margin: the v3 IV layout ((over & MASK) << N in voice.inc.c v3_next_iv0) is unreadable"]
    wrap_s = (1 << bits) * SUPERFRAME_MS / 1000.0
    if keydown_max_s <= 0:
        return ["crypto margin: MP_PA_INTERLOCK_S unreadable"]
    margin = wrap_s / keydown_max_s
    if margin < MIN_MARGIN:
        return ["MP_PA_INTERLOCK_S = %d s leaves only %.1fx margin to the end of the over's v3 IV space at "
                "%.1f s (2^%d superframes x %d ms). There the TX stops (crypto-core/test_sfc_wrap.c) — a "
                "muted over, and past it a carry would reuse the NEXT over's keystream. Raising the interlock "
                "is a PA decision; this is a CIPHER limit. If a longer over is genuinely wanted, widen the "
                "IV's superframe field — do not just raise the cap." % (keydown_max_s, margin, wrap_s, bits, SUPERFRAME_MS)]
    return []


RETIRED = ("MP_KEYDOWN_MAX_S", "MP_KEYDOWN_CAP_MS_MAX", "MP_RX_LISTEN_MAX_S")

# 7. The PA runaway threshold, pinned. Every other check is relative; this one fixes the value itself, so the interlock
# cannot move without a reviewed edit here (and the crypto margin above still bounds any new value).
INTERLOCK_PIN_S = 300


def audit(h, b, io, rf, eng):
    """Pure — takes the file texts, so --selftest can inject faults without touching the tree."""
    bad = []
    m = re.search(r"#define\s+MP_PA_INTERLOCK_S\s+(\d+)u?", h)
    if not m:
        return ["MP_PA_INTERLOCK_S is GONE from monparse.h — the single source of truth for every TX "
                "duration. Nothing else may define one."], None
    interlock_s = int(m.group(1))

    # 1. PA_HOT_MAX_MS derived, in the SAME place
    if not re.search(r"#define\s+PA_HOT_MAX_MS\s+\(MP_PA_INTERLOCK_S\s*\*\s*1000u?\)", h):
        bad.append("PA_HOT_MAX_MS must be DERIVED from MP_PA_INTERLOCK_S in monparse.h")
    if re.search(r"^\s*#define\s+PA_HOT_MAX_MS", io, re.M):
        bad.append("io.inc.c re-defines PA_HOT_MAX_MS — that is the SECOND place a duration gets "
                   "decided, which is what R-B2 forbids. It belongs in monparse.h only.")

    # 2. the retired caps stay retired
    for name in RETIRED:
        for where, txt in (("monparse.h", h), ("io.inc.c", io), ("rf.inc.c", rf), ("engine.inc.c", eng)):
            for ln in txt.splitlines():
                if name in ln and not re.match(r"\s*[/*]", ln):
                    bad.append("%s: %s is RETIRED — it was a second hard limit. Use "
                               "MP_PA_INTERLOCK_S." % (where, name))

    # 3. no second hard limit ships by default
    if not re.search(r"g_keydown_max_ms\s*=\s*PA_HOT_MAX_MS", rf):
        bad.append("`rf keydown` (g_keydown_max_ms) must DEFAULT to PA_HOT_MAX_MS. A smaller default "
                   "is a second hard limit: it used to be 10 s, so a requested 180 s key ran 10 s.")
    mt = re.search(r"#define\s+HW_TX_TOT_MS\s+(\d+)u?", eng)
    if not mt:
        bad.append("HW_TX_TOT_MS not found in engine.inc.c")
    elif int(mt.group(1)) != 0:
        bad.append("HW_TX_TOT_MS is %s — the TOT must ship OFF (0). A non-zero default is a second "
                   "hard limit, and it ended sustained tests at 30 s." % mt.group(1))
    if re.search(r"g_hw_tot_start\s*=\s*DWT_CYCCNT", eng) or \
       re.search(r"DWT_CYCCNT\s*-\s*g_hw_tot_start", eng):
        bad.append("the TOT is back on DWT_CYCCNT, which WRAPS AT 35.79 s — it cannot measure its own "
                   "limit past the wrap. Use g_pa_hot_ms, the wrap-safe clock the interlock uses.")

    # the opt-in TOT is ARMED by the one key path (hw_apply, on a NEW key) and disarmed by its un-key — armed anywhere
    # narrower (`hw ambecap` alone), `hw tot <ms>` would limit no real over.
    if not re.search(r"const int newkey = !g_tx_active;.*?if\(newkey && g_tx_active\) hw_tot_arm\(\);", eng, re.S) \
            or not re.search(r"rf_tx_off\(\);[^\n]*\n\s*hw_tot_disarm\(\);", eng):
        bad.append("hw_apply() does not arm the TOT on a new key (and disarm it on the un-key) — `hw tot` limits no real "
                   "over")

    # 6. the crypto margin
    bad += check_crypto_margin(interlock_s)

    # 7. the absolute value
    if interlock_s != INTERLOCK_PIN_S:
        bad.append("MP_PA_INTERLOCK_S is %d s but check_keydown_caps pins %d s (INTERLOCK_PIN_S). This is the PA runaway "
                   "threshold: moving it is a reviewed change to both, not a one-line edit to monparse.h"
                   % (interlock_s, INTERLOCK_PIN_S))
    return bad, interlock_s


PTTP_DEFAULT = re.compile(r"^volatile uint16_t g_pttp_secs\s*=\s*MP_PA_INTERLOCK_S\s*;", re.M)


def check_pttp(main_txt):
    """the front-panel PTT hold cap (`ptt secs`, g_pttp_secs in main.c) must DEFAULT to the interlock: a short default
    (8 s) stops every held front-panel over at 8 s — a second hard limit. Pure, for the selftest."""
    if not PTTP_DEFAULT.search(main_txt):
        return ["main.c: g_pttp_secs (`ptt secs`, the front-panel over's hold cap) must DEFAULT to MP_PA_INTERLOCK_S — a "
                "smaller default is a second hard limit (8 s stopped every held over)"]
    return []


def main():
    if "--selftest" in sys.argv:
        return selftest()
    h   = HDR.read_text()
    b   = BCTL.read_text()
    io  = (pathlib.Path(fwsrc.path("io.inc.c"))).read_text()
    rf  = (pathlib.Path(fwsrc.path("rf.inc.c"))).read_text()
    eng = (pathlib.Path(fwsrc.path("engine.inc.c"))).read_text()

    bad, interlock_s = audit(h, b, io, rf, eng)
    if interlock_s is None:
        print("check_keydown_caps FAILED:\n   " + bad[0]); return 1

    # 4. the Python mirror
    m = re.search(r"^PA_INTERLOCK_S\s*=\s*([0-9]+)", b, re.M)
    if not m:
        bad.append("benchctl.PA_INTERLOCK_S missing — recipes have no mirrored constant to derive from")
    elif int(m.group(1)) != interlock_s:
        bad.append("MIRROR DRIFT: firmware MP_PA_INTERLOCK_S=%d but benchctl.PA_INTERLOCK_S=%s"
                   % (interlock_s, m.group(1)))
    if not re.search(r"^KEYDOWN_CAP_MS\s*=\s*\(?PA_INTERLOCK_S", b, re.M):
        bad.append("benchctl.KEYDOWN_CAP_MS must be DERIVED from PA_INTERLOCK_S, not written out")

    bad += check_pttp((pathlib.Path(fwsrc.path("main.c"))).read_text())   # the front-panel over's hold cap

    # 5. no stray literals (stray_literals — one implementation, proven by the selftest's mutants).
    files = {f: f.read_text(errors="replace")
             for f in sorted(list((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))) + [pathlib.Path(fwsrc.path("monparse.h"))] + list(RECIPES.glob("*.py")))}
    bad += stray_literals(files)


    if bad:
        print("check_keydown_caps FAILED:")
        for x in bad:
            print("   " + x)
        return 1
    wrap = (1 << (v3_sf_bits() or 0)) * SUPERFRAME_MS / 1000.0
    print("duration caps: ONE constant MP_PA_INTERLOCK_S=%ds (PA_HOT=%dms) — the only hard limit; "
          "no retired macros; rf keydown defaults to it; TOT ships OFF; crypto margin %.1fx; "
          "pinned at %d s" % (interlock_s, interlock_s * 1000, wrap / interlock_s, INTERLOCK_PIN_S))
    return 0


# Duration caps that are NOT bench key-downs and legitimately keep their own limit; each states why, so the list
# cannot quietly absorb a real one. Note: the key is matched as a SUBSTRING of the line, so it must END on a character
# that a widened literal cannot share — `secs>60u`, `secs > 60:` — or `secs > 600` slips through (R-C5: a substring
# standing in for a token fails open; the selftest plants it).
DECLARED = {
    ("panel.inc.c", "secs > 180u"):    "keypad-map DIAGNOSTIC duration, not a TX key-down",
    ("devcheck.inc.c", "secs > 255u"): "uint8 clamp for the fault record, not a duration cap",
    ("rf.inc.c", "secs>60u"):          "`rf rxwatch` RX diagnostic listen — receive only, no PA",
    ("sct.inc.c", "secs>60u"):         "`sct tape listen` capture window — receive only, no PA",
    ("vbert.py", "ref and secs > 60:"): "ref=hackrf IQ file size (8 MB/s), not a key-down cap",
    # the min() form, reviewed one by one:
    ("pairota.py", '"hsecs", "90")), 150)'): "HackRF capture length (IQ file size), not a key-down cap",
    ("pairota.py", '"beacon", "90")), 180)'): "pairing SESSION budget — each OFFER airs ~4.5 s; not one key-down",
    ("pairota.py", '(beaconsecs + 45))), 190)'): "the joiner's RX listen (RX has no cap) sized to cover the beacon",
    ("joinota.py", '"beacon", "90")), 180)'): "the invite's offer SESSION budget (pairota's) — each OFFER airs ~4.5 s; not one key-down",
    ("joinota.py", '"finish", "260")), 400)'): "how long the recipe WAITS for both wizards (polls only), not a key-down",
    # the ORACLE's stream window for an operator's SMS — stock's own radio, nothing of this firmware keys; its size is
    # the stream log, not a PA limit
    ("smscap.py", '"hold", "90")), 200)'): "oracle iocap STREAM window (stock radio, operator's SMS), not a key-down",
    # the stock iocap stream's REACH (one arm, clamped to 255 s by iocap_stream) — a refusal of a run that cannot be
    # streamed, not a hold the radio keys for
    ("stocktx.py", "if need_s <= STREAM_REACH_S:"): "stock iocap stream reach (one arm), not a key-down cap",
}


RECIPE_WINDOW_MAX_S = 60   # a min() literal at or below this is a recipe's measurement window, not a hold cap


_LIT = re.compile(r"(?<![\w.])((?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?)(?:\s*\*\s*(?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?))*)(?![\w.])")


def _lit_value(expr):
    """A literal or a product of literals (`5*60`, `0x127`, `295.0`) -> its value."""
    v = 1.0
    for t in re.split(r"\s*\*\s*", expr):
        v *= int(t, 16) if t.lower().startswith("0x") else float(t)
    return v


def stray_literals(files):
    """files: {Path: text}. -> list of 'hardcodes a duration cap' problems (comment lines and declared caps exempt)."""
    out = []
    for f, text in files.items():
        consts = {m.group(1): _lit_value(m.group(2)) for m in
                  re.finditer(r"(?m)^([A-Z][A-Z0-9_]*)\s*=\s*((?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?)(?:\s*\*\s*(?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?))*)\s*(?:#|$)", text)}
        lines = text.splitlines()
        for i, ln in enumerate(lines, 1):
            if re.match(r"\s*[/*#]", ln) or "check_keydown_caps" in ln:
                continue
            # a min( split across lines: the statement is read up to its balanced close
            if f.suffix == ".py" and "min(" in ln and ln.count("(") > ln.count(")"):
                k = i
                while ln.count("(") > ln.count(")") and k < len(lines) and k < i + 6:
                    ln = ln + " " + lines[k].strip(); k += 1
            m2 = re.search(r"secs\s*>=?\s*\d+u?|rxwin\s*=\s*min\(\s*\d+|rf keydown \d+", ln)   # `>=` too
            if m2 and not any(k[0] == f.name and k[1] in ln for k in DECLARED):
                out.append("%s:%d hardcodes a duration cap — derive it from MP_PA_INTERLOCK_S: %s"
                           % (f.name, i, ln.strip()[:70]))
                continue
            # the clamp FORM the recipes actually use: `secs = max(10, min(int(x), 295))` must fail (R-C5 fail-open). A
            # literal above RECIPE_WINDOW_MAX_S inside a min() on a secs line is a long-hold cap and must be derived
            # (B.PA_INTERLOCK_S / KEYDOWN_MAX_S); at or below it, it is the recipe's own measurement window (an IQ-file
            # size, a listen slot), not a key-down limit. Also caught: floats / hex / products (`295.0`, `0x127`,
            # `5*60`), a NAMED constant (`HOLD = 295; min(secs, HOLD)`), a duration not called `secs`
            # (dur/hold/wait/timeout/*_s), a cap in MILLISECONDS (`min(ms, 290000)`), and "secs" matched inside a
            # string. Names and literals are read from the CODE (strings blanked); a *_ms / ms name compares against the
            # window x 1000.
            if f.suffix == ".py":
                code = re.sub(r"\"[^\"]*\"|'[^']*'", '""', ln)
                DUR = r"(secs?|\w+_secs?|dur\w*|hold\w*|wait\w*|timeout\w*|\w+_s|ms|\w+_ms)"
                dn = re.findall(r"\b" + DUR + r"\b", code)
                # an inline clamp with no duration-named VARIABLE: the duration is the args.get KEY (a string, blanked
                # above — read it from the raw line, but only as an args.get key, never free text)
                dn += re.findall(r"args\.get\(\s*[\"']" + DUR + r"[\"']", ln)
                # a bare `s` / `t` key (`args.get("s", ...)`) is a duration too
                dn += re.findall(r"args\.get\(\s*[\"']([st])[\"']", ln)
                if not dn:
                    continue
                limit = RECIPE_WINDOW_MAX_S * (1000 if all(n == "ms" or n.endswith("_ms") for n in dn) else 1)
                # the comparison form on any duration name (`if hold > 295: hold = 295`, `dur >= 300`), with literals /
                # products / named constants, not only `secs > N`; and the REVERSED forms: `300 <= secs`, `295 < hold`
                # (LIT left of a `<`) and `secs < 295` / a ternary `secs if secs < 295 else 295` (DUR left of a `<`) —
                # the same cap, flipped
                NUM = r"((?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?)(?:\s*\*\s*(?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?))*|[A-Z][A-Z0-9_]*)"
                cmps = [(cm.group(1), cm.group(2)) for cm in re.finditer(r"\b" + DUR + r"\s*(?:>=?|<=?)\s*" + NUM, code)]
                cmps += [(cm.group(2), cm.group(1)) for cm in re.finditer(r"(?<![\w.])" + NUM + r"\s*(?:<=?|>=?)\s*" + DUR + r"\b", code)]
                for nm, rhs in cmps:
                    v = consts.get(rhs) if rhs[:1].isalpha() else _lit_value(rhs)
                    lim1 = RECIPE_WINDOW_MAX_S * (1000 if (nm == "ms" or nm.endswith("_ms")) else 1)
                    if v is not None and v > lim1 and not any(k[0] == f.name and k[1] in ln for k in DECLARED):
                        out.append("%s:%d compares a duration against a literal %g — a long-hold cap must be derived from "
                                   "B.PA_INTERLOCK_S (MP_PA_INTERLOCK_S): %s" % (f.name, i, v, ln.strip()[:70]))
                        break
                for mm in re.finditer(r"\bmin\(", code):
                    d, j = 0, mm.end() - 1
                    for j in range(mm.end() - 1, len(code)):
                        d += code[j] == "("; d -= code[j] == ")"
                        if d == 0:
                            break
                    vals = [_lit_value(x) for x in _LIT.findall(code[mm.end():j])]
                    vals += [consts[n] for n in re.findall(r"\b[A-Z][A-Z0-9_]*\b", code[mm.end():j]) if n in consts]
                    if any(v > limit for v in vals) and not any(k[0] == f.name and k[1] in ln for k in DECLARED):
                        out.append("%s:%d clamps a duration with a literal %g in min() — a long-hold cap must be "
                                   "derived from B.PA_INTERLOCK_S (MP_PA_INTERLOCK_S): %s"
                                   % (f.name, i, max(vals), ln.strip()[:70]))
                        break
    return out


def selftest():
    """Reintroduce each fault and require the matching check to catch it (R-C3)."""
    from gateproof import code_mutant              # code-anchored mutants (comments never anchor an injection)
    h   = HDR.read_text();  b  = BCTL.read_text()
    io  = (pathlib.Path(fwsrc.path("io.inc.c"))).read_text()
    rf  = (pathlib.Path(fwsrc.path("rf.inc.c"))).read_text()
    eng = (pathlib.Path(fwsrc.path("engine.inc.c"))).read_text()
    base, _ = audit(h, b, io, rf, eng)
    if base:
        print("SELFTEST: tree not clean, cannot inject:"); [print("   ", x) for x in base]; return 1

    cases = [
        ("interlock gone",  h.replace("#define MP_PA_INTERLOCK_S", "#define MP_WAS_HERE"), b, io, rf, eng,
         "MP_PA_INTERLOCK_S is GONE"),
        ("2nd PA_HOT",      h, b, io + "\n#define PA_HOT_MAX_MS 1000u\n", rf, eng, "re-defines PA_HOT_MAX_MS"),
        ("retired macro",   h, b, io, rf + "\nstatic uint32_t x = MP_KEYDOWN_MAX_S;\n", eng, "is RETIRED"),
        ("keydown default", h, b, io, rf.replace("g_keydown_max_ms = PA_HOT_MAX_MS",
                                                 "g_keydown_max_ms = 10000u"), eng, "must DEFAULT to PA_HOT_MAX_MS"),
        ("TOT back on",     h, b, io, rf, eng.replace("#define HW_TX_TOT_MS      0u",
                                                      "#define HW_TX_TOT_MS      30000u"), "must ship OFF"),
        ("TOT on DWT",      h, b, io, rf, eng.replace("g_hw_tot_start = g_pa_hot_ms + 1u",
                                                      "g_hw_tot_start = DWT_CYCCNT"), "WRAPS AT 35.79 s"),
        ("TOT never armed", h, b, io, rf, eng.replace("        if(newkey && g_tx_active) hw_tot_arm();\n", ""), "does not arm the TOT on a new key"),
        ("TOT never disarmed", h, b, io, rf, code_mutant(eng, r"rf_tx_off\(\);\s*(?P<x>hw_tot_disarm\(\);)", "", scope=r"static \w+ hw_apply\s*\("), "does not arm the TOT on a new key"),
        ("crypto margin",   h.replace("#define MP_PA_INTERLOCK_S  300u",
                                      "#define MP_PA_INTERLOCK_S  1200u"), b, io, rf, eng, "margin"),
        # inside the crypto margin (1474.6 s / 240 s = 6.1x), so only the pin can catch it
        ("interlock moved", h.replace("#define MP_PA_INTERLOCK_S  300u",
                                      "#define MP_PA_INTERLOCK_S  240u"), b, io, rf, eng, "pins 300 s"),
    ]
    ok = True
    # the stray-literal scan's injected faults (R-C3): a widened declared cap (the substring fail-open), a fresh
    # undeclared cap, and the declared line itself, which must still pass.
    from pathlib import Path as _P
    vb = _P("vbert.py")
    lit = [("declared cap widened 60->600", {vb: "    if ref and secs > 600:\n"}, True),
           ("undeclared recipe cap",        {_P("other.py"): "    if secs > 45:\n"}, True),
           ("the declared line itself",     {vb: "    if ref and secs > 60:\n"}, False),
           ("a min() hold clamp",  {_P("other.py"): '    secs = max(10, min(int(args.get("secs", "290")), 295))\n'}, True),
           ("min(N, ...) form",    {_P("other.py"): '    secs = max(5, min(400, int(args.get("secs", "60"))))\n'}, True),
           ("a derived clamp",     {_P("other.py"): '    secs = max(10, min(int(args.get("secs", "290")), B.PA_INTERLOCK_S - 5))\n'}, False),
           ("a 20 s window",       {_P("other.py"): '    secs = min(int(args.get("secs", "6")), 20)\n'}, False),
           # the float / hex / product / named forms
           ("a float cap",        {_P("other.py"): '    secs = min(int(args.get("secs", "60")), 295.0)\n'}, True),
           ("a hex cap",          {_P("other.py"): '    secs = min(int(args.get("secs", "60")), 0x127)\n'}, True),
           ("a product cap",      {_P("other.py"): '    secs = min(int(args.get("secs", "60")), 5*60)\n'}, True),
           ("a named constant",   {_P("other.py"): 'HOLD = 295\n    secs = min(int(args.get("secs", "60")), HOLD)\n'}, True),
           ("a `dur` name",       {_P("other.py"): '    dur = min(int(args.get("dur", "60")), 295)\n'}, True),
           ("a ms cap",           {_P("other.py"): '    hold_ms = min(int(args.get("ms", "60000")), 290000)\n'}, True),
           ("a 20 000 ms window",  {_P("other.py"): '    wait_ms = min(int(args.get("ms", "6000")), 20000)\n'}, False),
           ("'secs' only in a string", {_P("other.py"): '    n = min(len(rows), 100); log("%d secs" % n)\n'}, False),
           # the comparison forms
           ("secs >= 300",        {_P("other.py"): '    if secs >= 300:\n'}, True),
           ("hold > 295 clamp",   {_P("other.py"): '    if hold > 295: hold = 295\n'}, True),
           ("inline min, no var", {_P("other.py"): '    f(min(int(args.get("secs", "60")), 295))\n'}, True),
           ("min( over 2 lines",  {_P("other.py"): '    secs = min(int(args.get("secs", "60")),\n               295)\n'}, True),
           ("a 30 s window compare", {_P("other.py"): '    if wait_s > 30: wait_s = 30\n'}, False),
           # the reversed / ternary / bare-key forms
           ("300 <= secs",        {_P("other.py"): '    if 300 <= secs:\n'}, True),
           ("295 < hold",         {_P("other.py"): '    if 295 < hold: hold = 295\n'}, True),
           ("a ternary cap",      {_P("other.py"): '    secs = secs if secs < 295 else 295\n'}, True),
           ("a bare s key",       {_P("other.py"): '    n = min(int(args.get("s", "60")), 295)\n'}, True),
           ("10 <= secs floor",   {_P("other.py"): '    if 10 <= secs:\n'}, False)]
    for name, files, want_bad in lit:
        got = bool(stray_literals(files))
        good = got == want_bad
        print("  %-28s -> %s" % (name, ("CAUGHT" if got else "passed") + ("" if good else "  !! WRONG !!")))
        ok = ok and good
    for name, ch, cb, cio, crf, ceng, want in cases:
        found = audit(ch, cb, cio, crf, ceng)[0]
        hit = [f for f in found if want in f]
        print("  %-16s -> %s" % (name, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
    # the front-panel hold cap: the tree passes, an 8 s default (and a hard 10) must be caught
    mt = (pathlib.Path(fwsrc.path("main.c"))).read_text()
    for name, txt, want_bad in (("ptt hold = interlock", mt, False),
                                ("ptt hold 8 s", mt.replace("g_pttp_secs = MP_PA_INTERLOCK_S;", "g_pttp_secs = 8;"), True),
                                ("ptt hold 10u", mt.replace("g_pttp_secs = MP_PA_INTERLOCK_S;", "g_pttp_secs = 10u;"), True)):
        got = bool(check_pttp(txt)); good = got == want_bad
        print("  %-28s -> %s" % (name, ("CAUGHT" if got else "passed") + ("" if good else "  !! WRONG !!")))
        ok = ok and good
    nlit = sum(1 for x in lit if x[2])      # the count it prints is the count that ran
    print("SELFTEST:", "%d/%d injected faults caught (+%d must-pass)" % (len(cases) + nlit, len(cases) + nlit,
                                                                       len(lit) - nlit) if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main())

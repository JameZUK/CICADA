#!/usr/bin/env python3
"""check_recipe_commands — every console command a bench recipe sends must actually exist.

A recipe that sends a command the firmware does not have gets an "unknown command" line back and carries on. Nothing
fails, the run completes, the artifact is written — and the probe that was supposed to answer a question silently
answered nothing. Same shape as an orphaned unit: no runtime symptom, so it survives indefinitely (a typo in a qualify
probe reports nothing about its subsystem, on the instrument used to qualify a build after a flash).

WHAT IT CHECKS
  The FIRST WORD of every literal command string a recipe sends is a real top-level command, checked against main.c's
  DISPATCHER.

  Note: AGAINST THE DISPATCHER, NOT COMMANDS.md — and the difference is the whole point. COMMANDS.md is built from
  cmd_help() and therefore lists what is DOCUMENTED, not what EXISTS: `audio`, `usb`, `log`, `tone` and `rw` are real,
  dispatched commands that recipes send successfully, and a manifest check reports them as failures (14 of them). A
  gate that fails on correct data gets switched off. Existence is a property of the dispatcher.

WHAT IT DELIBERATELY DOES NOT CHECK
  · SUBCOMMANDS and arguments. `rtc sync` is verified as far as `rtc`; proving the subcommand exists would mean parsing
    each command's own argv handling, and a gate that is wrong about its subject is worse than no gate. The first word
    is where typos actually land.
  · Strings built with % formatting — the command is not knowable statically, and guessing would produce false
    positives. Counted and reported so the blind spot is visible rather than silent.

THE SHARED LIBRARIES TOO. The NAND backup / arm / verify and font-load sequences live in firmware/tools/nandlib.py,
shared with the user tool nandtool.py. Their commands are sent as `<radio>.cmd("...")`, not B.mon, so SHARED lists those
files and the same first-word check runs on every literal `.cmd("...")` in them.
"""
import contextlib, io, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
RECIPES = os.path.join(ROOT, "bench", "recipes")
MAIN    = fwsrc.path("main.c")

# Not monitor commands: benchctl/host-side verbs some recipes pass through the same helpers.
ALLOW = {"", "sleep", "wait"}

def known_commands():
    """Every token main.c's dispatch() compares against — i.e. what the firmware ACCEPTS."""
    src = open(MAIN, encoding="utf-8").read()
    i = src.find("static void dispatch(")
    if i < 0:
        return None
    body = src[i:src.find("\nstatic ", i + 10)]
    return set(re.findall(r'streq\(c,\s*"([a-z0-9_]+)"\)', body))

LINE_MAX = 95                     # main.c repl: char line[96] (== mon_client.LINE_MAX; firmware read below)
# host modules the recipes import that send console commands themselves (`.cmd("...")`): checked like a recipe
SHARED = [os.path.join(ROOT, "firmware", "tools", n) for n in ("nandlib.py", "nandtool.py")]
SHARED_CMD = re.compile(r'''\.cmd\(\s*(['"])(.*?)\1''')


def main(recipes=None, shared=None):
    recipes = recipes or RECIPES
    shared = SHARED if shared is None else shared
    cmds = known_commands()
    if not cmds:
        print("FAIL: could not find dispatch() in main.c to read the command list from")
        return 1

    fails, checked, dynamic = [], 0, 0
    # B.mon(sid, "cmd ...")  and  ("cmd ...", secs, "why") table entries
    pat = re.compile(r"""B\.mon\(\s*[^,]+,\s*(['"])(.*?)\1""" r"""|^\s*\(\s*(['"])([a-z][a-z0-9 _]*)\3\s*,\s*\d+\s*,""",
                     re.M)
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py"):
            continue
        src = open(os.path.join(recipes, fn), encoding="utf-8").read()
        for m in pat.finditer(src):
            cmd = m.group(2) if m.group(2) is not None else m.group(4)
            if cmd is None:
                continue
            # THE CONSOLE LINE IS 95 CHARACTERS (main.c repl line[96]). A longer line is refused whole (a line run cut
            # short would lose its last key and could answer OK). A literal that cannot fit is a recipe that can never
            # work. (Built commands: mon_client refuses them at send.)
            if len(cmd) > LINE_MAX:
                fails.append("%s sends a %d-character command — the console line is %d characters (main.c repl); split it: "
                             "`%s...`" % (fn, len(cmd), LINE_MAX, cmd[:40]))
            if "%" in cmd:
                dynamic += 1
                continue
            first = cmd.strip().split()[0] if cmd.strip() else ""
            if first in ALLOW:
                continue
            checked += 1
            if first not in cmds:
                fails.append("%s sends `%s` — `%s` is not a command the firmware has "
                             "(an unknown command is answered and IGNORED, so the probe would look "
                             "healthy and report nothing)" % (fn, cmd, first))
    for path in shared:
        if not os.path.isfile(path):
            fails.append("%s is listed in SHARED but does not exist (moved? update the list)" % path)
            continue
        fn = os.path.basename(path)
        for m in SHARED_CMD.finditer(open(path, encoding="utf-8").read()):
            cmd = m.group(2)
            if len(cmd) > LINE_MAX:
                fails.append("%s sends a %d-character command — the console line is %d characters (main.c repl)"
                             % (fn, len(cmd), LINE_MAX))
            if "%" in cmd:
                dynamic += 1
                continue
            first = cmd.strip().split()[0] if cmd.strip() else ""
            if first in ALLOW:
                continue
            checked += 1
            if first not in cmds:
                fails.append("%s sends `%s` — `%s` is not a command the firmware has (an unknown command is answered "
                             "and IGNORED)" % (fn, cmd, first))

    # ONE OWNER FOR TX POWER CAPS. `rf apccap` / benchlib.link_apc_for are sent/resolved ONLY by
    # _common.txapc_cap/txapc_restore, which takes a CALIBRATED level name. A recipe sending RAW DAC counts is wrong:
    # the same number is 20-45 dB apart on two radios' PAs (a raw count once made a healthy radio look deaf). A
    # deliberate raw threshold mechanism (ctlqual's ARQ mute / time-sync ramp ladder) must say so on the line:
    # `# RAW-APC-OK: <why>`.
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py") or fn == "_common.py":
            continue
        for i, ln in enumerate(open(os.path.join(recipes, fn), encoding="utf-8").read().splitlines(), 1):
            code = ln.split("#", 1)[0]
            if ("\"rf apccap" in code or "'rf apccap" in code or "link_apc_for(" in code) and "RAW-APC-OK" not in ln:
                fails.append("%s:%d sets a TX APC cap itself — use _common.txapc_cap (calibrated level names), or "
                             "mark a deliberate raw threshold mechanism `# RAW-APC-OK: <why>`" % (fn, i))
            # a mechanism that caps temporarily must restore the RUN's cap, not lift every cap: restoring `rf apccap ff`
            # silently ends a txapc= run's cap mid-run. Only _common.txapc_restore (the run's own end) may send the
            # literal uncap.
            if re.search(r"[\"']rf apccap ff[\"']", code):
                fails.append("%s:%d lifts the APC cap (`rf apccap ff`) itself — a temporary cap must restore the RUN's "
                             "cap (txapc=), and only _common.txapc_restore ends it" % (fn, i))

    # a capture's bounded wait must not be SWALLOWED: `except ...: pass` after `.wait(timeout=)` leaves the capture
    # running, and its file is then read while still being written.
    swallow = re.compile(r"\.wait\(timeout=[^\n]*\n\s*except[^\n:]*:\s*(?:\n\s*)?pass\b")
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py"):
            continue
        src = open(os.path.join(recipes, fn), encoding="utf-8").read()
        for m in swallow.finditer(src):
            fails.append("%s:%d swallows a capture's wait timeout (`except: pass`) — kill it (ctx.procs.kill) and VOID the "
                         "measurement, do not read a file still being written" % (fn, src.count("\n", 0, m.start()) + 1))

    # a HackRF capture is RUN-OWNED: started via _common.hackrf_rx (registered in run.procs, bounded by an inner
    # `timeout`) or ctx.procs.spawn — never a raw Popen, which teardown and a signal cannot see.
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py") or fn == "_common.py":
            continue
        ls = [l.split("#", 1)[0] for l in open(os.path.join(recipes, fn), encoding="utf-8").read().splitlines()]
        for i, ln in enumerate(ls):
            if re.search(r"\bPopen\(", ln) and "hackrf_transfer" in " ".join(ls[i:i + 3]):
                fails.append("%s:%d starts hackrf_transfer with a raw Popen — outside run.procs, teardown cannot kill it; "
                             "use _common.hackrf_rx" % (fn, i + 1))

    # a spawned child is killed by THE ONE KILL (ctx.procs.kill -> benchctl.kill_proc: the whole group + an in-container
    # hackrf_transfer). A bare `p.kill()` signals the `toolbox run` client only — the capture or the `-t` REPLAY inside
    # the container keeps running.
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py") or fn == "_common.py":
            continue
        for i, ln in enumerate(open(os.path.join(recipes, fn), encoding="utf-8").read().splitlines(), 1):
            code = re.sub(r"\"[^\"]*\"|'[^']*'", '""', ln.split("#", 1)[0])
            if re.search(r"(?<!procs)(?<!self)\.kill\(\s*\)", code) and "KILL-OK:" not in ln:   # KILL-OK: a selftest's own stand-in
                fails.append("%s:%d kills a child with a bare .kill() — use ctx.procs.kill(p) (the group + the in-container "
                             "process)" % (fn, i))

    # a HEX value interpolated BARE into a monitor command: the monitor's parse_num reads a leading `d` as the DECIMAL
    # prefix, so "%x" of 0xd0..0xdf / 0xd000.. sends "d0" = 0 (0xd6 -> 6). Write `0x%x` (or benchlib.hexarg) in every
    # command string.
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py"):
            continue
        for i, ln in enumerate(open(os.path.join(recipes, fn), encoding="utf-8").read().splitlines(), 1):
            code = ln.split("#", 1)[0]
            if re.search(r"(mon\(|\.cmd\()", code) and re.search(r"\"[^\"]*\s%0?\d*x\b[^\"]*\"", code):
                fails.append("%s:%d interpolates a bare %%x into a monitor command — a value starting with `d` is read as "
                             "DECIMAL; write 0x%%x / benchlib.hexarg" % (fn, i))

    # every txapc_cap() result is CHECKED: discarding `ok_` measures an uncapped radio logged as capped (the helper's
    # docstring says every caller refuses). The next 3 code lines must test the ok flag (`if not ok_`, `if not (ok_
    # ...`, or a `... if ok_ ...` return).
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py") or fn == "_common.py":
            continue
        ls = [l.split("#", 1)[0] for l in open(os.path.join(recipes, fn), encoding="utf-8").read().splitlines()]
        for i, ln in enumerate(ls):
            m = re.search(r"^\s*(\w+)\s*,\s*\w+\s*=\s*(?:C\.)?txapc_cap\(", ln)
            if not m:
                continue
            ok = m.group(1)
            nxt = " ".join(ls[i + 1:i + 4])
            if not re.search(r"\bif\s+not\s+\(?\s*%s\b|\bif\s+%s\b" % (ok, ok), nxt):
                fails.append("%s:%d calls txapc_cap() and never tests `%s` — a failed cap would key the radio UNCAPPED "
                             "while the log says capped" % (fn, i + 1, ok))

    fails += link_level_rule(recipes)

    for f in sorted(set(fails)):
        print("FAIL: " + f)
    if fails:
        print("check_recipe_commands: %d FAILURE(S)" % len(set(fails)))
        return 1
    print("check_recipe_commands: PASS — %d literal commands across the recipes + %d shared module(s) all exist "
          "(%d built dynamically and not checkable)" % (checked, len(shared), dynamic))
    return 0

HOP_ENABLING = re.compile(r"""["'](?:hop on|hop range|hop add|plan load|plan on|plan add|plan force)\b""")
RTC_HOP = fwsrc.path("rtc_hop.inc.c")
# the firmware's `hop` status line, as hop_ranges_khz reads it: each fragment below is printed by rtc_hop.inc.c
HOP_PRINTS = ['puts_("hop "); puts_(g_hop_mode?"RANGE":"LIST"); puts_(" N="); putdec(hop_N());',
              'puts_(in ? " [" : " (");', 'puts_("..");', 'puts_(" @"); putdec(g_bp.r[i].step_Hz); puts_("Hz x");',
              'puts_(in ? "]" : ")");', 'puts_("ch:");']


def link_level_unit(BL):
    """behaviour of the two pure functions the link level goes through, on canned radio output -> [problem].
    A function that RAISES on these inputs is a problem too (reported, never a crash of the gate)."""
    try:
        return _link_level_unit(BL)
    except Exception as e:
        return ["the link-level functions raised %s: %s on the canned inputs" % (type(e).__name__, e)]


def _link_level_unit(BL):
    out = []
    two = ("hop\r\nhop RANGE N=3520 slot=0 ctr=0   [400000..479960 @40000Hz x2000] [136000..173975 @25000Hz x1520]  bands=U+V"
           "  band-change=live  fh=on  edge-in=117ms\r\n")
    def eq(what, got, want):
        if got != want:
            out.append("%s: got %r, want %r" % (what, got, want))
    eq("hop_ranges_khz(a two-band plan)", BL.hop_ranges_khz(two), [(400000, 479960), (136000, 173975)])
    eq("hop_ranges_khz(a range in round brackets is NOT hopped)",
       BL.hop_ranges_khz("hop RANGE N=2000 slot=1 ctr=4   [400000..479960 @40000Hz x2000] (136000..173975 @25000Hz x1520)  bands=U"),
       [(400000, 479960)])
    eq("hop_ranges_khz(N=0 = not hopping)", BL.hop_ranges_khz("hop LIST N=0 slot=0 ctr=0  ch:  band-change=live  fh=off"), [])
    eq("hop_ranges_khz(LIST mode)", BL.hop_ranges_khz("hop LIST N=2 slot=0 ctr=0  ch: 439950 440050  band-change=live  fh=on"),
       [(439950, 439950), (440050, 440050)])
    for bad in ("", "unknown command: hop", "hop RANGE N=5 slot=0 ctr=0   bands=U"):
        eq("hop_ranges_khz(%r) is UNREADABLE, never 'not hopping'" % bad, BL.hop_ranges_khz(bad), None)
    sid = next(iter(BL.LINK_APC))
    keep = dict(BL.LINK_APC_SPAN)
    try:
        BL.LINK_APC_SPAN.clear()
        k = BL.LINK_APC_KHZ
        eq("link_apc_for(the bench channel)", BL.link_apc_for(sid, [(k, k)])[0], BL.LINK_APC[sid])
        eq("link_apc_for(a plan away from the bench channel, no span measured)", BL.link_apc_for(sid, [(400000, 479960)])[0], None)
        eq("link_apc_for(one range on the bench channel, one away)", BL.link_apc_for(sid, [(k, k), (136000, 173975)])[0], None)
        eq("link_apc_for(no frequencies given)", BL.link_apc_for(sid, [])[0], None)
        eq("link_apc_for(a radio with no entry)", BL.link_apc_for("0" * 8, [(k, k)])[0], None)
        BL.LINK_APC_SPAN[sid] = ((400000, 480000, "0x5a"),)
        eq("link_apc_for(a plan inside a measured span) is THAT span's level", BL.link_apc_for(sid, [(400000, 479960)])[0], "0x5a")
        eq("link_apc_for(the bench channel) keeps the fixed-channel entry", BL.link_apc_for(sid, [(k, k)])[0], BL.LINK_APC[sid])
        eq("link_apc_for(two bands, only one measured)", BL.link_apc_for(sid, [(400000, 479960), (136000, 173975)])[0], None)
        BL.LINK_APC_SPAN[sid] = ((400000, 480000, "0x5a"), (136000, 174000, "0x5a"))
        eq("link_apc_for(two bands, both measured at one level)", BL.link_apc_for(sid, [(400000, 479960), (136000, 173975)])[0], "0x5a")
        BL.LINK_APC_SPAN[sid] = ((400000, 480000, "0x5a"), (136000, 174000, "0x3c"))
        eq("link_apc_for(two bands measured at DIFFERENT levels)", BL.link_apc_for(sid, [(400000, 479960), (136000, 173975)])[0], None)
    finally:
        BL.LINK_APC_SPAN.clear(); BL.LINK_APC_SPAN.update(keep)
    for s_, spans in BL.LINK_APC_SPAN.items():
        if s_ not in BL.LINK_APC or not all(len(r) == 3 and 100000 <= r[0] <= r[1] <= 600000
                                            and re.fullmatch(r"0x[0-9a-f]{2}", str(r[2])) for r in spans):
            out.append("LINK_APC_SPAN[%s] = %r: a radio with no LINK_APC, or an entry that is not (lo_khz, hi_khz, \"0x..\") "
                       "— the level carries its base (R-M5)" % (s_, spans))
    return out


def link_level_e2e(common_path):
    """The cap function itself, loaded from `common_path` with the radio's console STUBBED -> [problem]. What a link
    cap must do, end to end: applied on the bench channel; REFUSED on a fixed channel elsewhere, on the two-band plan, when
    `hop` does not read and when the tuned frequency does not read; a calibrated level is unaffected; link_check refuses once
    hopping comes on under a link cap and has nothing to hold after the restore; a measured span is honoured."""
    import importlib.util
    for d in (os.path.join(ROOT, "bench"), HERE):
        if d not in sys.path:
            sys.path.insert(0, d)
    try:
        spec = importlib.util.spec_from_file_location("zz_common_e2e", common_path)
        C = importlib.util.module_from_spec(spec); spec.loader.exec_module(C)
        import benchlib as BL
    except Exception as e:
        return ["_common.py could not be loaded for the stubbed run (%s: %s) — the link-level behaviour is unproven" % (type(e).__name__, e)]
    wide = ("hop RANGE N=3520 slot=0 ctr=0   [400000..479960 @40000Hz x2000] [136000..173975 @25000Hz x1520]  bands=U+V"
            "  band-change=live  fh=on\r\n")
    off = "hop LIST N=0 slot=0 ctr=0  ch:  band-change=live  fh=off\r\n"
    sid = next(iter(BL.LINK_APC)); k = BL.LINK_APC_KHZ
    class Ctx:
        def log(self, m): pass
    state = {"hop": off, "khz": k, "sent": []}
    def mon(_sid, cmd, read_secs=12, idle_gap=None):
        state["sent"].append(cmd)
        if cmd == "hop": return state["hop"]
        if cmd == "dmr2 vbert show": return ("vbert: off sf=0 khz=%d t=0 txp=0\r\n" % state["khz"]) if state["khz"] else "?"
        if cmd.startswith("rf apccap"): return "cap=0x%02x\r\n" % (int(cmd.split()[-1], 16) & 0xFF)
        if cmd == "rf pwr": return "  levels here (APC dec): vlow=71 low=92 mid=120 high=160 turbo=200\n"
        return ""
    out, real, keep = [], C.B.mon, dict(BL.LINK_APC_SPAN)
    def run(label, hop, khz, level, want_ok):
        state.update(hop=hop, khz=khz, sent=[]); C._RUN_LINK.clear(); C._RUN_APC.clear()
        ok, _v = C.txapc_cap(Ctx(), level, sid)
        capped = any(c.startswith("rf apccap") for c in state["sent"])
        if ok != want_ok or capped != want_ok:
            out.append("stubbed txapc_cap, %s: ok=%s, a cap was %ssent — want %s" % (label, ok, "" if capped else "NOT ", "applied" if want_ok else "REFUSED, nothing sent"))
    try:
        C.B.mon = mon; BL.LINK_APC_SPAN.clear()
        run("link on the bench channel", off, k, "link", True)
        run("link on a fixed channel 284 MHz away", off, 155550, "link", False)
        run("link on the two-band hop plan", wide, k, "link", False)
        run("link, `hop` unreadable", "", k, "link", False)
        run("link, not hopping and the tuned frequency unreadable", off, 0, "link", False)
        run("a calibrated level on the two-band plan", wide, k, "vlow", True)
        state.update(hop=off, khz=k, sent=[]); C._RUN_LINK.clear()
        ok, _v = C.txapc_cap(Ctx(), "link", sid); a = C.link_check(Ctx(), sid); state["hop"] = wide; b = C.link_check(Ctx(), sid)
        if (ok, a, b) != (True, True, False):
            out.append("stubbed link_check: cap on the bench channel ok=%s, check=%s, then hopping on -> check=%s — want True, True, False" % (ok, a, b))
        C.txapc_restore(Ctx(), sid)
        if not C.link_check(Ctx(), sid):
            out.append("stubbed link_check still refuses after txapc_restore (no link cap is in force)")
        BL.LINK_APC_SPAN[sid] = ((400000, 480000, "0x5a"), (136000, 174000, "0x5a"))
        run("link on the two-band plan WITH a measured span", wide, k, "link", True)
        if "rf apccap 0x5a" not in state["sent"]:
            out.append("stubbed txapc_cap on a measured plan sent %r — want the SPAN's level, `rf apccap 0x5a`"
                       % [c for c in state["sent"] if c.startswith("rf apccap")])
    except Exception as e:
        out.append("the stubbed run raised %s: %s" % (type(e).__name__, e))
    finally:
        C.B.mon = real; BL.LINK_APC_SPAN.clear(); BL.LINK_APC_SPAN.update(keep)
    return out


def link_level_rule(recipes, BL=None):
    """A LINK LEVEL IS LOOKED UP FOR THE FREQUENCIES THE RUN TRANSMITS ON. benchlib.LINK_APC is a raw PA drive measured
    on one fixed channel; applied to a two-band hop plan it can be too weak for a radio (quick re-key 4 of 12 against 12
    of 12 at Very Low), which then reads as a firmware fault. -> [problem]:
      (a) _common.txapc_cap reads the radio's own ranges (tx_ranges_khz), REFUSES when they do not read, and gets the level
          only through benchlib.link_apc_for(sid, rng); nothing in the recipes reads the LINK_APC table itself;
      (b) a recipe that both caps (txapc_cap) and turns hopping on must re-check (`link_check(`), or mark the cap as taken
          after its hop set-up (`LINK-AFTER-HOP:` on that line);
      (c) the two pure functions behave (link_level_unit), and the `hop` line they parse is still what the firmware prints."""
    out = []
    cp = os.path.join(recipes, "_common.py")
    if os.path.exists(cp):
        src = open(cp, encoding="utf-8").read()
        m = re.search(r"^def txapc_cap\(.*?(?=^def )", src, re.S | re.M)
        body = m.group(0) if m else ""
        need = [("reads the radio's own ranges", r"\n        rng = tx_ranges_khz\(sid\)\n        if rng is None:\n(?:[^\n]*\n){1,3}            return False, None\n"),
                ("gets the level through link_apc_for", r"\n        spec, why = BL\.link_apc_for\(sid, rng\)\n        if not spec:\n(?:[^\n]*\n){1,3}            return False, None\n"),
                ("records what the cap was looked up for", r"\n        _RUN_LINK\[sid\] = rng\n")]
        for what, rx in need:
            if not re.search(rx, body):
                out.append("_common.txapc_cap no longer %s (rule a) — `txapc=link` would again apply a level to "
                           "frequencies it was never measured on" % what)
        if not re.search(r"^def tx_ranges_khz\(sid\):.*?BL\.hop_ranges_khz\(B\.mon\(sid, \"hop\"", src, re.S | re.M):
            out.append("_common.tx_ranges_khz no longer reads the radio's `hop` line through benchlib.hop_ranges_khz (rule a)")
    for fn in sorted(os.listdir(recipes)):
        if not fn.endswith(".py"):
            continue
        ls = open(os.path.join(recipes, fn), encoding="utf-8").read().splitlines()
        code = [l.split("#", 1)[0] for l in ls]
        for i, c in enumerate(code, 1):
            if re.search(r"\bLINK_APC\s*(\[|\.get\()", c) or (fn != "_common.py" and re.search(r"\blink_apc_for\(", c)):
                out.append("%s:%d reads the link level itself — only _common.txapc_cap may, through benchlib.link_apc_for(sid, "
                           "ranges) (rule a)" % (fn, i))
        if fn == "_common.py":
            continue
        caps = [i for i, c in enumerate(code) if re.search(r"\btxapc_cap\(", c)]
        if caps and any(HOP_ENABLING.search(c) for c in code):
            if not any(re.search(r"\blink_check\(", c) for c in code) and not all("LINK-AFTER-HOP:" in ls[i] for i in caps):
                out.append("%s caps a radio (txapc_cap) and turns hopping on, with no `link_check(` after its hop set-up and no "
                           "`LINK-AFTER-HOP:` on the cap line(s) — a link level holds only on the frequencies it was measured "
                           "on (rule b)" % fn)
    if BL is None:
        sys.path.insert(0, HERE)
        import benchlib as BL
    out += link_level_unit(BL)
    if os.path.exists(cp):
        out += link_level_e2e(cp)
    fw = open(RTC_HOP, encoding="utf-8", errors="ignore").read()
    for frag in HOP_PRINTS:
        if frag not in fw:
            out.append("rtc_hop.inc.c no longer prints %r — benchlib.hop_ranges_khz parses the `hop` status line by that "
                       "format (rule c): update both together" % frag)
    return out


def selftest():
    """A recipe that sends a command the firmware does not have must be caught.

    Note: AND THE CONVERSE MATTERS AS MUCH. Checked against COMMANDS.md — the DOCUMENTED surface — recipes that work
    would fail, because `audio`, `usb`, `log`, `tone` and `rw` are real dispatched commands that `help` does not list. A
    gate that fails on correct data gets switched off, so the clean case is asserted here too."""
    import shutil, tempfile

    def quiet(path):
        """Run the gate without its own output — 25 selftests run on every build now."""
        with contextlib.redirect_stdout(io.StringIO()):
            return main(path)

    d = tempfile.mkdtemp(prefix="recipecmds")
    bad = 0
    try:
        for f in os.listdir(RECIPES):
            if f.endswith(".py"):
                shutil.copy(os.path.join(RECIPES, f), d)
        if quiet(d) != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "the real recipes, unmutated"); bad += 1
        else:
            print("  %-52s -> clean" % "the real recipes, unmutated")
        open(os.path.join(d, "zz_selftest.py"), "w").write(
            'def run(ctx, args):\n    B.mon(sid, "notacommand now")\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a recipe sending a command that does not exist")
            bad += 1
        else:
            print("  %-52s -> caught" % "a recipe sending a command that does not exist")
        os.remove(os.path.join(d, "zz_selftest.py"))
        # a SHARED module's `.cmd("...")` is checked too (the NAND / font sequences live in nandlib.py)
        sh = os.path.join(d, "zz_shared_lib.txt")
        open(sh, "w").write('def f(radio):\n    return radio.cmd("notacommand now", read_secs=4)\n')
        with contextlib.redirect_stdout(io.StringIO()):
            r_sh = main(d, shared=[sh])
        os.remove(sh)
        if r_sh == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a shared module sending a command that does not exist"); bad += 1
        else:
            print("  %-52s -> caught" % "a shared module sending a command that does not exist")
        # a REAL but undocumented command must NOT be flagged — the false-positive that killed draft 1
        open(os.path.join(d, "zz_ok.py"), "w").write(
            'def run(ctx, args):\n    B.mon(sid, "audio bootstate")\n')
        if quiet(d) != 0:
            print("  %-52s -> *** FALSE POSITIVE *** (draft 1 failed exactly here)"
                  % "a real command that `help` does not document"); bad += 1
        else:
            print("  %-52s -> correctly allowed" % "a real command that `help` does not document")
        # a recipe capping APC itself (raw count) must be caught; the marked mechanism must not
        open(os.path.join(d, "zz_apc.py"), "w").write(
            'def run(ctx, args):\n    B.mon(sid, "rf apccap 2c", read_secs=6)\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a recipe sending its own raw `rf apccap`"); bad += 1
        else:
            print("  %-52s -> caught" % "a recipe sending its own raw `rf apccap`")
        open(os.path.join(d, "zz_apc.py"), "w").write(
            'def run(ctx, args):\n    B.mon(sid, "rf apccap 0x%x" % 3, read_secs=6)  # RAW-APC-OK: deliberate mute\n')
        if quiet(d) != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "a marked deliberate raw mechanism"); bad += 1
        else:
            print("  %-52s -> correctly allowed" % "a marked deliberate raw mechanism")
        open(os.path.join(d, "zz_apc.py"), "w").write(
            'def run(ctx, args):\n    B.mon(sid, "rf apccap ff", read_secs=6)  # RAW-APC-OK: restore of a mute\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a phase lifting the run's cap with ff"); bad += 1
        else:
            print("  %-52s -> caught" % "a phase lifting the run's cap with ff")
        os.remove(os.path.join(d, "zz_apc.py"))
        open(os.path.join(d, "zz_hrf.py"), "w").write(
            'import subprocess\ndef run(ctx, args):\n    p = subprocess.Popen(["toolbox", "run",\n        "hackrf_transfer", "-r", "x.iq"])\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a raw Popen of hackrf_transfer"); bad += 1
        else:
            print("  %-52s -> caught" % "a raw Popen of hackrf_transfer")
        os.remove(os.path.join(d, "zz_hrf.py"))
        open(os.path.join(d, "zz_wait.py"), "w").write(
            'def run(ctx, args):\n    try:\n        sp.wait(timeout=5)\n    except Exception:\n        pass\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a swallowed capture wait"); bad += 1
        else:
            print("  %-52s -> caught" % "a swallowed capture wait")
        os.remove(os.path.join(d, "zz_wait.py"))
        open(os.path.join(d, "zz_kill.py"), "w").write(
            'def run(ctx, args):\n    try: cap.wait(timeout=5)\n    except Exception: cap.kill()\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a bare cap.kill()"); bad += 1
        else:
            print("  %-52s -> caught" % "a bare cap.kill()")
        open(os.path.join(d, "zz_kill.py"), "w").write(
            'def run(ctx, args):\n    try: cap.wait(timeout=5)\n    except Exception: ctx.procs.kill(cap)\n')
        if quiet(d) != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "ctx.procs.kill(cap)"); bad += 1
        else:
            print("  %-52s -> correctly allowed" % "ctx.procs.kill(cap)")
        os.remove(os.path.join(d, "zz_kill.py"))
        open(os.path.join(d, "zz_hex.py"), "w").write('def run(ctx, args):\n    B.mon(sid, "rf w 1f %x" % 0xd2f3)\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a bare %x in a monitor command"); bad += 1
        else:
            print("  %-52s -> caught" % "a bare %x in a monitor command")
        open(os.path.join(d, "zz_hex.py"), "w").write('def run(ctx, args):\n    B.mon(sid, "rf w 1f 0x%x" % 0xd2f3)\n')
        if quiet(d) != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "an explicit 0x%x"); bad += 1
        else:
            print("  %-52s -> correctly allowed" % "an explicit 0x%x")
        os.remove(os.path.join(d, "zz_hex.py"))
        open(os.path.join(d, "zz_cap.py"), "w").write(
            'def run(ctx, args):\n    ok_, cap = C.txapc_cap(ctx, args["txapc"], tx)\n    capped = bool(cap)\n    return 0\n')
        if quiet(d) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a txapc_cap result never checked"); bad += 1
        else:
            print("  %-52s -> caught" % "a txapc_cap result never checked")
        open(os.path.join(d, "zz_cap.py"), "w").write(
            'def run(ctx, args):\n    ok_, cap = C.txapc_cap(ctx, args["txapc"], tx)\n    if not ok_:\n        return 1\n')
        if quiet(d) != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "a checked txapc_cap"); bad += 1
        else:
            print("  %-52s -> correctly allowed" % "a checked txapc_cap")
        os.remove(os.path.join(d, "zz_cap.py"))
        # the link level: a recipe that caps and then turns hopping on; the chokepoint's own structure; the behaviour
        def case(label, want_caught):
            nonlocal bad
            got = quiet(d) != 0
            if got != want_caught:
                print("  %-52s -> *** %s ***" % (label, "NOT CAUGHT" if want_caught else "FALSE POSITIVE")); bad += 1
            else:
                print("  %-52s -> %s" % (label, "caught" if want_caught else "correctly allowed"))
        capz = 'def run(ctx, args):\n    ok_, cap = C.txapc_cap(ctx, args["txapc"], tx)%s\n    if not ok_:\n        return 1\n    B.mon(tx, "hop on")\n%s'
        open(os.path.join(d, "zz_link.py"), "w").write(capz % ("", ""))
        case("a recipe that caps, then turns hopping on", True)
        open(os.path.join(d, "zz_link.py"), "w").write(capz % ("", "    if not C.link_check(ctx, tx):\n        return 1\n"))
        case("... and re-checks with link_check", False)
        open(os.path.join(d, "zz_link.py"), "w").write(capz.replace('B.mon(tx, "hop on")', 'B.mon(tx, "hop clear")') % ("", ""))
        case("a recipe that caps, then only CLEARS hopping", False)
        open(os.path.join(d, "zz_link.py"), "w").write('def run(ctx, args):\n    v = BL.LINK_APC.get(tx)\n')
        case("a recipe reading the LINK_APC table itself", True)
        os.remove(os.path.join(d, "zz_link.py"))
        common = open(os.path.join(RECIPES, "_common.py"), encoding="utf-8").read()
        for label, old, new in (
                ("txapc_cap assumes the bench channel when unreadable", "        if rng is None:\n            ctx.log(\"  ⛔ txapc=link: %s's `hop`",
                 "        if rng is None:\n            rng = [(440000, 440000)]\n        if rng is None:\n            ctx.log(\"  ⛔ txapc=link: %s's `hop`"),
                ("txapc_cap reads the table, not the lookup", "        spec, why = BL.link_apc_for(sid, rng)\n", "        spec, why = BL.LINK_APC.get(sid), \"\"\n"),
                ("txapc_cap applies an unmeasured level anyway", "        if not spec:\n            ctx.log(\"  ⛔ txapc=link: %s — measure it there",
                 "        if not spec:\n            spec = BL.LINK_APC.get(sid)\n        if not spec:\n            ctx.log(\"  ⛔ txapc=link: %s — measure it there"),
                ("tx_ranges_khz stops reading the radio", 'r = BL.hop_ranges_khz(B.mon(sid, "hop", read_secs=8) or "")', "r = []")):
            if common.count(old) != 1:
                print("  %-52s -> *** MUTANT ANCHOR MISSING ***" % label); bad += 1; continue
            open(os.path.join(d, "_common.py"), "w", encoding="utf-8").write(common.replace(old, new))
            case(label, True)
            # ... and by BEHAVIOUR alone, not only by the text rule: the stubbed run of the mutated file must fail
            if not link_level_e2e(os.path.join(d, "_common.py")):
                print("  %-52s -> *** NOT CAUGHT by the stubbed run ***" % label); bad += 1
            else:
                print("  %-52s -> caught by the stubbed run too" % "   (behaviour)")
        open(os.path.join(d, "_common.py"), "w", encoding="utf-8").write(common)
        if link_level_e2e(os.path.join(d, "_common.py")):
            print("  %-52s -> *** FALSE POSITIVE ***" % "the stubbed run of the real _common.py"); bad += 1
        else:
            print("  %-52s -> clean (10 cases)" % "the stubbed run of the real _common.py")
        # the behaviour: the same unit checks against a benchlib whose coverage test / parser is broken must FAIL
        import importlib.util
        blsrc = open(os.path.join(HERE, "benchlib.py"), encoding="utf-8").read()
        for label, old, new in (
                ("link_apc_for answers for any frequency", "    if all(LINK_APC_KHZ - LINK_APC_TOL_KHZ <= a and b <= LINK_APC_KHZ + LINK_APC_TOL_KHZ for a, b in ranges):\n", "    if True:\n"),
                ("link_apc_for: any ONE range covered is enough", "    out = [r for r, g in zip(ranges, got) if not g]\n    if out:\n", "    out = [r for r, g in zip(ranges, got) if not g]\n    if len(out) == len(ranges):\n"),
                ("link_apc_for: the plan gets the FIXED-channel level", "    return lv.pop(), \"\"\n", "    return v, \"\"\n"),
                ("link_apc_for: differing levels, the first one wins", "    if len(lv) != 1:\n", "    if not lv:\n"),
                ("hop_ranges_khz reads an unreadable line as 'not hopping'", "    m = _HOP_LINE_RE.search(hop_text or \"\")\n    if not m:\n        return None\n",
                 "    m = _HOP_LINE_RE.search(hop_text or \"\")\n    if not m:\n        return []\n"),
                ("hop_ranges_khz counts a bracketed-out range", 're.findall(r"\\[(\\d+)\\.\\.(\\d+) @\\d+Hz x\\d+\\]", rest)', 're.findall(r"[\\[(](\\d+)\\.\\.(\\d+) @\\d+Hz x\\d+[\\])]", rest)')):
            if blsrc.count(old) != 1:
                print("  %-52s -> *** MUTANT ANCHOR MISSING ***" % label); bad += 1; continue
            mp = os.path.join(d, "zz_benchlib_mut.py")
            open(mp, "w", encoding="utf-8").write(blsrc.replace(old, new))
            spec = importlib.util.spec_from_file_location("zz_benchlib_mut", mp)
            mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)
            os.remove(mp)
            import benchlib as _real                   # the copy sits in a scratch dir: give it the real one's site file
            mod.load_site(_real.site()["path"])
            if not link_level_unit(mod):
                print("  %-52s -> *** NOT CAUGHT ***" % label); bad += 1
            else:
                print("  %-52s -> caught" % label)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    # the 95-character console line: a literal that cannot fit is caught; one that fits is not
    d2 = tempfile.mkdtemp(prefix="rcmd435_")
    try:
        long_cmd = "chan set " + " ".join("rx=440000" for _ in range(10))      # 108 characters
        open(os.path.join(d2, "zz_long.py"), "w").write('def run(ctx, args):\n    B.mon(sid, "%s")\n' % long_cmd)
        if quiet(d2) == 0:
            print("  %-52s -> *** NOT CAUGHT ***" % "a literal longer than the console line"); bad += 1
        else:
            print("  %-52s -> caught" % "a literal longer than the console line")
        open(os.path.join(d2, "zz_long.py"), "w").write('def run(ctx, args):\n    B.mon(sid, "%s")\n' % long_cmd[:LINE_MAX])
        if quiet(d2) != 0:
            print("  %-52s -> *** FALSE POSITIVE ***" % "a literal of exactly 95 characters"); bad += 1
        else:
            print("  %-52s -> correctly allowed" % "a literal of exactly 95 characters")
    finally:
        shutil.rmtree(d2, ignore_errors=True)
    # the gate's 95 must BE the firmware's line: read main.c's repl buffer
    m = re.search(r"static void repl\(void\)\s*\{\s*char line\[(\d+)\]", open(MAIN, encoding="utf-8", errors="ignore").read())
    if not m or int(m.group(1)) - 1 != LINE_MAX:
        print("  %-52s -> *** MISMATCH *** (main.c line[%s])" % ("LINE_MAX == main.c repl line[] - 1", m.group(1) if m else "?")); bad += 1
    else:
        print("  %-52s -> same (%d)" % ("LINE_MAX == main.c repl line[] - 1", LINE_MAX))
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main())

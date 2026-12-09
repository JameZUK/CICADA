"""con — run ONE console command and save the COMPLETE reply to a run artifact.

Why: every other way of reading a radio truncates. `rescue` prints an ANSWERED line that is cut to a couple of hundred
characters, and the run dir keeps only run.log, so a long reply (`log`, `dmr2 stat`, `fault`, `sct tape dump`) is
UNREADABLE over the very transport used to read instruments (the PTT timeline prints at the END of `dmr2 stat`, and
the persistent `log` holds dozens of records). A diagnostic you cannot retrieve is not a diagnostic.

This writes the WHOLE reply to <run>/con_<who>.txt and prints only a size line. Read the artifact. Exit 1 when the
radio answered nothing (an ABSENT reading) or a keying command's guard refused.

Warning: read-only by convention, not by enforcement. It sends whatever is passed, including something that keys the
PA; `recipecmdcheck` verifies the command EXISTS, not that it is safe. A keying command (keys_pa) gets the FH clear on
both radios first (or fh=keep's check), but it is better passed through a recipe that declares it.

Args: who=tx|rx|m<i>  cmd="<console command>[ ; <next> ...]"  secs=60 (read window)  gap=8 (idle gap that ends the read)
      who= names a bench radio as the run log tags it: tx, rx, or m<i> for the site's member i; any other name is refused.
      Several commands separated by " ; " run back to back in ONE session (a firmware time window, e.g. the menu).
      `@wait N` in the sequence waits N s ON THE HOST (at most WAIT_MAX_S) and sends nothing: a check that runs on the
      radio for minutes (a Radio Check ramping through five steps) is read back in the same run, before the teardown
      retunes the bench and reloads the plans under it (`ctl ping ; @wait 150 ; ctl ping show`). Any other `@` step is
      refused before anything is sent.
      reboot=1  soft-reset the radio FIRST, through the ONE reboot (_common.reboot: waits for it back on USB, restores the
                bench channel), then run cmd: a FRESH-BOOT reference reading (the FM-excursion state survives every
                re-entry and rail cycle and clears only on a reboot, so it needs a before/after read of the same radio).
      fh=keep   a KEYING session on the radios' OWN hopping channel, as stored: the path a hand radio uses. A keying
                command normally gets the FH clear on both radios (a plan re-armed by a flash, against a fixed receiver),
                which also means nothing keyed through `con` is tested while hopping. With fh=keep nothing is cleared;
                instead BOTH radios must read ARMED on the SAME plan (`hop` N > 0, `plan` digest equal) or the session is
                refused, so one hopping and one not, or two plans, cannot pass it. Nothing is changed, so there is
                nothing to restore.
"""
import os, re, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

RX_REQUIRED = False
NO_PREFLIGHT = True          # reading a counter is not a measurement that needs the RF env qualified

# A KEYING command through `con` gets the preflight's own guard (benchctl.fh_clear_home) on EVERY member first, or is
# refused: after a flash the saved hop plan re-arms, so the TX hops (441275, 438700 kHz) against a receiver fixed on
# 440000 and a "control" decodes 0.
KEYING = ("dmr2 tx", "ptt", "rf keydown", "ctl send", "ctl ping", "pb advert", "aestx",
          "paproof", "dmr2 walkone", "txpwr check", "rtc sync req",
          # the plan share (TRANSMITS), every call verb, the pairing beacon, the SCT's own BER pattern (txcarrier uses
          # it), a keypad press (can fire Radio Check or Pairing from the menu) and the hop carrier demo
          "plan advert", "plan push", "call to", "call answer", "call reject", "call end", "pair auto",
          "dmr2 ber", "keys press", "hop tx",
          # the analog FM over and the carrier instrument (without the FH clear the hop engine retunes the analog
          # receiver between commands, and a capture reads the hop's AT1846S state, not the analog entry's)
          "hw atx", "rf tx",
          # the pairing beacon and a single offer (pair_wire.inc.c)
          "pair beacon", "pair offer",
          # the mastership grant: bpw_service airs CFG_GRANT (BPW_GRANT_TRIES) as soon as `plan grant` arms it; and the
          # registry, which bpw_service airs to the net on its next quiet pass (bandplan_store.inc.c `plan net send`)
          "plan grant", "plan net send",
          # four that reach hw_apply(HW_TX): the drive probe (APC 0x30, ~3 s), `hw apply tx` (5 s), and the two SCT
          # instruments whose `pa` argument keys (taken whole: the FH clear is harmless on their listen-only form, a
          # missed key is not)
          "rf txprobe", "hw apply tx", "hw txlisten", "hw ambecap",
          # the range test's request keys this radio AND makes every answering radio key twice (its report and its
          # echo, on its own, with no harness command), so both need the guard. Bare `ctl echo` (the report) and
          # `ctl echo replies ...` (a RAM override) only read / set.
          "ctl echo go", "ctl echo replay", "ctl bulk tx")
READ_ONLY = ("ctl ping show",)   # a keying prefix whose subcommand only READS


WAIT_RE = re.compile(r"^@wait\s+(\d+)$")
WAIT_MAX_S = 600          # one host wait: a run is bounded (R-B4), whatever is asked


def keys_pa(cmd):
    """True when a console command keys the PA (prefix match on whole words, so `ptt pwr` counts and `pttx` does not)."""
    c = " ".join(cmd.lower().split())
    if any(c == r or c.startswith(r + " ") for r in READ_ONLY): return False
    return any(c == k or c.startswith(k + " ") for k in KEYING)


def keying_set(sid, members):
    """Pure (--selftest): the radios a keying console command must find on one channel — the radio it runs on and EVERY
    bench member, in order, each once (not only the tx/rx pair: a third member left hopping cannot hear the keyer)."""
    return list(dict.fromkeys([sid] + list(members)))


def fh_keep_ok(reads):
    """fh=keep's whole decision, pure (host-tested by --selftest): reads = {serial: (`hop` reply, `plan` reply)}.
    -> (ok, {serial: (N or None, digest or None)}). ok only when EVERY radio is armed (N > 0), every digest was read, and all
    of them agree. An unreadable reply is a refusal, never a pass (R-C5)."""
    import re
    st = {}
    for sid, (hop, plan) in reads.items():
        hm = re.search(r"hop\s+(?:RANGE|LIST)\s+N=(\d+)", hop or "")
        dm = re.search(r"digest=([0-9a-f]+)", plan or "")
        st[sid] = (int(hm.group(1)) if hm else None, dm.group(1) if dm else None)
    ok = (len(st) >= 2 and all(n and d for n, d in st.values()) and len(set(st.values())) == 1)
    return ok, st


def run(ctx, args):
    import benchctl as B
    import benchlib as BL

    who  = args.get("who", "rx")
    cmd  = args.get("cmd", "")
    secs = max(5, min(B.PA_INTERLOCK_S, int(args.get("secs", "60"))))   # the interlock, not a literal 300 (R-B2)
    gap  = max(2, min(60,  int(args.get("gap",  "8"))))
    if not cmd:
        ctx.log("con: nothing to send — pass cmd=\"<console command>\"")
        return 1
    import _common as C
    sid = C.by_tag(who)
    if sid is None:
        ctx.log("con: who=%r is not a bench radio — one of %s" % (who, " ".join(t for t, _ in B.bench_ids())))
        return 1
    # the radio, and every member a keying command meets: a member left hopping while the keyer sits on the bench channel
    # hears nothing of it (2026-12-02 17:42Z: the third member, hopping its plan through the master's Radio Check: pings_rx=0)
    near = keying_set(sid, C.members())

    # Several commands, one session: cmd="a ; b ; c" runs them in order back to back. A sequence that must happen
    # inside a firmware window cannot be split across runs: the menu closes after MENU_EXIT_MS (15 s) without a key,
    # and one `con` run costs ~30 s, so `keys press GREEN` then `keys press DOWN` in two runs presses DOWN on a closed
    # menu (and steps the channel). Each reply is headed by its command so the artifact still reads command by
    # command. Warning: `keys press GREEN` on a confirm-gated item ARMS it and a second GREEN RUNS it; some of those
    # transmit, so navigate on purpose.
    cmds = [c.strip() for c in cmd.split(" ; ") if c.strip()]
    badat = [c for c in cmds if c.startswith("@") and not WAIT_RE.match(c)]
    if badat:
        ctx.log("  ⛔ con: %s — the only host step is `@wait N`; nothing was sent" % ", ".join("`%s`" % c for c in badat))
        return 1
    if args.get("reboot", "0") == "1":
        import _common as C
        ctx.log("con: rebooting %s first (reboot=1)" % sid)
        C.reboot(sid, ctx)
    ctx.log("con: %s <- %s  (read %ds, idle gap %ds)" % (sid, " ; ".join("`%s`" % c for c in cmds), secs, gap))
    if any(keys_pa(c) for c in cmds) and args.get("fh", "") == "keep":
        reads = {s_: (B.mon(s_, "hop", read_secs=10) or "", B.mon(s_, "plan", read_secs=10) or "")
                 for s_ in near}
        ok, st = fh_keep_ok(reads)
        ctx.log("  con fh=keep: %s" % "  ".join("%s hop N=%s plan %s" % (k, v[0], v[1]) for k, v in sorted(st.items())))
        if not ok:
            ctx.log("  ⛔ con: refusing a KEYING command with fh=keep — both radios must be hopping the SAME plan")
            return 1
        ctx.log("  con fh=keep: both armed on one plan — keying on the stored hopping channel, nothing cleared")
    elif any(keys_pa(c) for c in cmds):
        tags = {s_: t_ for t_, s_ in B.bench_ids()}
        for s_ in near:
            if not B.fh_clear_home(B.RadioMon(s_), ctx.log, "con-key " + tags.get(s_, s_), s_):
                ctx.log("  ⛔ con: refusing a KEYING command — FH would not clear on %s" % s_)
                return 1
    path, out = capture(ctx, sid, cmds, secs, gap, "con_%s.txt" % who)
    ctx.log("  wrote %d bytes -> %s" % (len(out), path))
    if not out:
        ctx.log("  ⚠ EMPTY. The radio answered nothing in the window. That is an ABSENT reading, not a")
        ctx.log("    zero: the console may be busy (a listen holds it), or the command produced no output.")
        return 1
    return 0


def capture(ctx, sid, cmds, secs, gap, name, _mon=None, _sleep=None):
    """THE ONE long-reply capture: each command's WHOLE reply, headed `=== <cmd>` when there are several, written to
    <run>/<name>. Returns (path, text). Used by `con` and by flash's boot-event check (one implementation, R-S5).
    `@wait N` is a host wait (capped at WAIT_MAX_S): nothing reaches the radio."""
    if _mon is None:
        import benchctl as B
        _mon = B.mon
    _sleep = _sleep or time.sleep
    out = ""
    for c in cmds:
        w = WAIT_RE.match(c)
        if w:
            n = min(int(w.group(1)), WAIT_MAX_S)
            _sleep(n)
            r = "(host wait %d s: nothing sent to the radio)\n" % n
        else:
            r = _mon(sid, c, read_secs=secs, idle_gap=float(gap)) or ""
        out += (("=== %s\n" % c) + r + ("" if r.endswith("\n") else "\n")) if len(cmds) > 1 else r
    path = ctx.artifact(name)
    with open(path, "w") as f:
        f.write(out)
    return path, out


def _selftest():
    """keys_pa() must catch every keying form we use and nothing that only READS."""
    yes = ["dmr2 tx 3", "dmr2 tx d2", "ptt sim 500", "ptt", "rf keydown", "ctl send 4", "ctl ping", "pb advert",
           "aestx", "txpwr check", "rtc sync req", "  DMR2   TX  3 ",
           "plan push", "plan advert", "call to 2", "call end", "pair auto", "dmr2 ber d11", "keys press GREEN", "hop tx 5",
           "hw atx 440000 2", "rf tx 440000",
           "rf txprobe 440000", "hw apply tx", "hw txlisten 3 2 1", "hw ambecap 4 1",
           "ctl echo go", "ctl echo replay 2", "ctl bulk tx 1584 p6", "plan net send"]
    no = ["dmr2 stat", "dmr2 rx", "hop", "id", "sct tape dump 0 3000", "ctl ping show", "pttx", "txpwr", "rtc sync",
          "plan show", "plan", "call", "pair", "keys", "hop txt", "plan net", "plan net sender",
          "hw mode analog", "rf txs", "rf tape on", "hw apply rx", "hw applyx",   # the read-only neighbours
          "ctl echo", "ctl echo replies off", "ctl echo golf", "ctl bulk", "ctl bulk rx 1584", "ctl bulk off"]
    bad = [c for c in yes if not keys_pa(c)] + [c for c in no if keys_pa(c)]
    # `@wait N`: a host wait inside one session — never sent to the radio, capped, not a keying command
    sent, slept = [], []
    class _Ctx:
        def artifact(self, name):
            import tempfile
            return os.path.join(tempfile.gettempdir(), "con_selftest_%d_%s" % (os.getpid(), name))
    _p, txt = capture(_Ctx(), "s1", ["ctl ping", "@wait 150", "ctl ping show", "@wait 9999"], 5, 2, "w.txt",
                      _mon=lambda sid, c, **k: sent.append(c) or "ok\n", _sleep=slept.append)
    try:
        os.remove(_p)
    except OSError:
        pass
    if sent != ["ctl ping", "ctl ping show"]:
        bad.append("@wait reached the radio, or a command was lost (sent %s)" % sent)
    if slept != [150, WAIT_MAX_S]:
        bad.append("@wait did not wait as asked, capped at %d (slept %s)" % (WAIT_MAX_S, slept))
    if "host wait 150 s" not in txt:
        bad.append("the artifact does not record the host wait")
    if keys_pa("@wait 150") or not WAIT_RE.match("@wait 150") or WAIT_RE.match("@wait") or WAIT_RE.match("@sleep 5"):
        bad.append("@wait parsing: a wait is not a keying command; `@wait` alone and other @ steps do not match")
    # the keying set is every member: a keying command on tx must clear the third member's hopping too (2026-12-02)
    ks = keying_set("tx1", ["tx1", "rx2", "m3"])
    if ks != ["tx1", "rx2", "m3"]:
        bad.append("keying_set(tx) = %s: the third member is not cleared" % ks)
    if keying_set("m3", ["tx1", "rx2", "m3"]) != ["m3", "tx1", "rx2"]:
        bad.append("keying_set(m3) does not start with the radio and keep each member once")
    pair_only = lambda sid, m: list(dict.fromkeys([sid] + list(m)[:2]))      # the old rule (R-C3): must differ
    if pair_only("tx1", ["tx1", "rx2", "m3"]) == ks:
        bad.append("the selftest cannot tell the pair-only rule from every member")
    # fh=keep: armed on one plan passes; one radio not hopping, two plans, an unread reply, a lone radio all refuse
    H = "hop RANGE N=3520 burst=on\n"; P = "plan: stored  digest=9f31c2aa77\n"
    for name, reads, want in (
            ("both armed, one plan",      {"a": (H, P), "b": (H, P)}, True),
            ("LIST plan, one plan",       {"a": ("hop LIST N=6\n", P), "b": ("hop LIST N=6\n", P)}, True),
            ("one radio not hopping",     {"a": (H, P), "b": ("hop RANGE N=0\n", P)}, False),
            ("NEITHER radio hopping (they agree, on nothing)", {"a": ("hop RANGE N=0\n", P), "b": ("hop RANGE N=0\n", P)}, False),
            ("two different plans",       {"a": (H, P), "b": (H, "plan: stored  digest=00aa11bb22\n")}, False),
            ("different sizes, one digest", {"a": (H, P), "b": ("hop RANGE N=6\n", P)}, False),
            ("a hop reply unread",        {"a": (H, P), "b": ("", P)}, False),
            ("a plan reply unread",       {"a": (H, P), "b": (H, "")}, False),
            ("one radio only",            {"a": (H, P)}, False)):
        if fh_keep_ok(reads)[0] is not want:
            bad.append("fh_keep_ok(%s) should be %s" % (name, want))
    # who=: every bench radio by its tag; anything else refused (the rule it replaced read every other name as the rx radio)
    ids = [("tx", "T"), ("rx", "R"), ("m2", "M")]
    def who_ok(fn):
        return fn("tx", ids) == "T" and fn("rx", ids) == "R" and fn("m2", ids) == "M" and fn("m3", ids) is None \
            and fn("both", ids) is None and fn("", ids) is None
    _here = os.path.dirname(os.path.abspath(__file__))       # the repository layout: bench/ and tools/ beside recipes/
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
    import _common as C
    if not who_ok(C.by_tag):
        bad.append("_common.by_tag: tx/rx/m2 must name their radios and m3/both/'' be refused")
    if who_ok(lambda w, i: "T" if w == "tx" else "R"):
        bad.append("the who= check passes the old tx-else-rx rule — it proves nothing")
    print("con selftest:", "PASSED" if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)

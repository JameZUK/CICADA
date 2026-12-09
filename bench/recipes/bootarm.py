"""bootarm — reboot bench radios n times, in parallel, and classify every boot's DMR arm from its HPI ring (idle? restart?).

Why: 23 of 571 flash boots (2026-11-05..12-08, five radios) restarted the SCT right after the boot arm's AMBE load —
`00 10 04` answered ~1.94 s later by an unsolicited `17 01`, then the restart loop (the #279 wedge; #142, #159). A rate
near 4 % cannot be judged on a handful of boots, and the evidence is in the .noinit HPI ring, which flash.py reads only
when a boot raised a fault. This reboots the chosen radios TOGETHER, n times, and reads every boot the same way:
  arm      the ring holds the boot arm's `00 2d 01` (field 2d). No 2d = the arm was not seen — never a pass.
  idle     the receiver idle (fields 19 / 18 / 1a) sits between the arm's 0x30 probe and its 2d: stock's FM->DMR opening
           move, which #159 runs at boot because the boot's analog channel entry leaves the receiver running.
  restart  a `U` record after the 2d (the firmware's own marker: an unsolicited 17-01, the SCT restarted itself).
  faults   `fault` since boot, read once the boot is BOOT_WINDOW_S old (flash.boot_faults: the flash check's own read).
Every ring is saved to the run (ring_<tag>_<k>.txt): a verdict can always be re-read from the raw (R-M4). A boot that
raised faults saves flash's whole boot-event set instead (BOOT_EVENT_CMDS: log, tape, ring), in the same one read.
A restarted SCT can stay wedged (#279: it survives PD6 and an MCU reboot), and every later boot of that radio would then
count the SAME fault again. So a restart is followed at once by the rail cycle that clears it (RAIL_CYCLE, the 12-08
recovery), saved as rail_<tag>_<k>.txt; a radio whose SCT does not read back V2.01.07BA after it is dropped from the
remaining cycles (its later boots are not counted) and the run fails.

It sends `reset` and reads; the radio boots on its own saved channel and plan (keep_fh), as a powered-up radio does. The
ONE reboot helper (_common.reboot) re-applies the run's APC cap and time-sync pause. It keys nothing itself; a booted
radio may key its own background traffic before the pause lands, as any boot does. The teardown restores the bench.

Exit 0 = every boot read, armed and without a restart (and, with expect=idle|noidle, the idle on every / no boot).
Args: who=all|<tag>[,<tag>...] (tx, rx, m<i>; default all)  n=10 (cycles: each reboots every chosen radio once)
      expect=any|idle|noidle (default any)

FLASH-BOOT TALLY (host only, reads files, touches no radio):  python3 bootarm.py --tally RUNS_DIR [--since YYYYMMDD[Thh]]
[--until YYYYMMDD[Thh]] [--stamps h1,h2]. The 23/570 were FLASH boots, and `bootarm` reboots with a soft `reset`: its
control (44781ecd, 2026-12-08) read 0 restarts in 59, so the restart rate is judged where it was counted — every `flash`
run's boot check (`fault` read; a boot that raised faults has its ring saved as bootevent_<sid>.txt, classified here
with the same classify()). Per build stamp: flash boots, read, 0-fault, fault boots, rings, armed, idle, restarts. A
0-fault boot is counted as "no restart" (a restart raises faults by the hundred); that is an inference, said so in the
output. Run against the lab's runs/ it reproduces the 2026-12-08 hand count (doc #159).
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

RX_REQUIRED = False
ALL_MEMBERS = True             # any member may be rebooted: every one must be prepared + proven healthy first
N_MAX = 60                     # cycles per run: 60 x ~60 s keeps one run inside an hour (R-B4: a run is bounded)
REC = re.compile(r"^\d+\s+\d+\s+([A-Za-z])\s+([0-9a-fA-F]{2})\b", re.M)   # `sct ring`: idx dt_us dir byte
IDLE_FIELDS = ("19", "18", "1a")
RAIL_CYCLE = ["adcsweep", "rf full", "sct ensure", "sct query 32"]   # the #279 recovery (con, 2026-12-08 07:3xZ)
SCT_OK = "07BA"                                                       # R-B6: the baseband every measurement needs


def classify(ring):
    """Pure (--selftest): one boot's `sct ring` text -> {arm, idle, restart}. arm: a field-2d send ('f 2d') is in the ring.
    idle: a receiver-idle field send (19/18/1a) after the LAST 0x30 probe before that 2d — the boot's analog fields
    (1a 80, 18 01, 19 …, which START the receiver) lie BEFORE the probe and must not count. restart: a 'U' record (unsolicited 17-01) after the 2d."""
    recs = [(t, b.lower()) for t, b in REC.findall(ring or "")]
    i2d = next((i for i, (t, b) in enumerate(recs) if t == "f" and b == "2d"), None)
    if i2d is None:
        return {"arm": False, "idle": False, "restart": False}
    probe = max((i for i, (t, b) in enumerate(recs[:i2d]) if t == "f" and b == "30"), default=-1)
    idle = any(t == "f" and b in IDLE_FIELDS for t, b in recs[probe + 1:i2d])
    restart = any(t == "U" for t, _ in recs[i2d:])
    return {"arm": True, "idle": idle, "restart": restart}


def ring_of(text):
    """Pure (--selftest): the `sct ring` reply inside a multi-command capture (its `=== sct ring` section — the tape
    dump's lines have the same shape and must not be read as ring records), or the whole text of a one-command one."""
    i = (text or "").find("=== sct ring")
    if i < 0:
        return text or ""
    j = text.find("\n=== ", i + 1)
    return text[i:j if j > 0 else None]


def verdict(boots, expect):
    """Pure (--selftest): boots = [{arm, idle, restart, faults}] -> (ok, why). Unread or unarmed boots are failures (an
    absent reading is never a pass); expect=idle|noidle demands the idle on every / on no armed boot."""
    why = []
    unread = sum(1 for b in boots if b is None)
    got = [b for b in boots if b is not None]
    if unread: why.append("%d boot(s) unread" % unread)
    noarm = sum(1 for b in got if not b["arm"])
    if noarm: why.append("%d boot(s) with no arm in the ring" % noarm)
    rs = sum(1 for b in got if b["restart"])
    if rs: why.append("%d SCT restart(s) after the AMBE load" % rs)
    armed = [b for b in got if b["arm"]]
    if expect == "idle" and any(not b["idle"] for b in armed):
        why.append("%d armed boot(s) WITHOUT the receiver idle (expect=idle)" % sum(1 for b in armed if not b["idle"]))
    if expect == "noidle" and any(b["idle"] for b in armed):
        why.append("%d armed boot(s) WITH the receiver idle (expect=noidle)" % sum(1 for b in armed if b["idle"]))
    if not boots: why.append("no boots")
    return (not why), why


FLASH_RUN = re.compile(r"RUN flash args=.*?'stamp': '([0-9a-f]{8})")
FLASH_ZERO = re.compile(r"\b([0-9a-f]{8}): boot check — 0 faults since the flash boot")
FLASH_UNREAD = re.compile(r"\b([0-9a-f]{8}): boot check (?:— `fault` UNREADABLE|could not run)")
FLASH_FAULT = re.compile(r"⚠ ([0-9a-f]{8}): (\d+) FAULT\(S\) SINCE THE FLASH BOOT")


def flash_boots(log, ring_text_of):
    """Pure (--selftest): one `flash` run's run.log text -> (stamp, [boot]). Each boot check line is one boot: 0 faults,
    UNREADABLE / could not run (faults None), or N faults with its ring classified from ring_text_of(sid) (the saved
    bootevent_<sid>.txt text, or None when it was not saved: ring False, arm/idle/restart None — unknown, not clean)."""
    m = FLASH_RUN.search(log or "")
    boots = []
    for line in (log or "").splitlines():
        z, u, f = FLASH_ZERO.search(line), FLASH_UNREAD.search(line), FLASH_FAULT.search(line)
        if z:
            boots.append({"sid": z.group(1), "faults": 0, "ring": False, "arm": None, "idle": None, "restart": None})
        elif u:
            boots.append({"sid": u.group(1), "faults": None, "ring": False, "arm": None, "idle": None, "restart": None})
        elif f:
            text = ring_text_of(f.group(1))
            b = {"sid": f.group(1), "faults": int(f.group(2)), "ring": text is not None}
            b.update(classify(ring_of(text)) if text is not None else {"arm": None, "idle": None, "restart": None})
            boots.append(b)
    return (m.group(1) if m else "?"), boots


def tally_rows(runs):
    """Pure (--selftest): [(stamp, [boot])] -> {stamp: counts}, plus "all". unknown = boots whose restart cannot be known
    (unread, or a fault boot with no saved ring); it is never folded into the clean count."""
    rows = {}
    for stamp, boots in runs:
        for key in (stamp, "all"):
            r = rows.setdefault(key, dict.fromkeys(("boots", "read", "zero", "fault", "rings", "armed", "idle",
                                                    "restarts", "unknown"), 0))
            for b in boots:
                r["boots"] += 1
                r["read"] += b["faults"] is not None
                r["zero"] += b["faults"] == 0
                r["fault"] += bool(b["faults"])
                r["rings"] += b["ring"]
                r["armed"] += bool(b["arm"])
                r["idle"] += bool(b["idle"])
                r["restarts"] += bool(b["restart"])
                r["unknown"] += b["restart"] is None and b["faults"] != 0     # unread, or faulted with no ring saved
    return rows


def _tally_main(argv):
    """--tally RUNS_DIR [--since T] [--until T] [--stamps a,b]: print the flash-boot tally (see the module docstring)."""
    opt = lambda k: argv[argv.index(k) + 1] if k in argv else None
    root = argv[argv.index("--tally") + 1]
    since, until, stamps = opt("--since") or "", opt("--until") or "~", opt("--stamps")
    want = set(stamps.split(",")) if stamps else None
    runs = []
    for d in sorted(os.listdir(root)):
        if not d.endswith("-flash") or not (since <= d < until):
            continue
        try:
            log = open(os.path.join(root, d, "run.log"), errors="replace").read()
        except OSError:
            continue
        def ring_text_of(sid, _d=d):
            try:
                return open(os.path.join(root, _d, "bootevent_%s.txt" % sid), errors="replace").read()
            except OSError:
                return None
        stamp, boots = flash_boots(log, ring_text_of)
        if want is None or stamp in want:
            runs.append((stamp, boots))
    rows = tally_rows(runs)
    print("flash-boot tally %s%s%s: %d run(s)" % (root, " since " + since if since else "",
                                                  " until " + until if until != "~" else "", len(runs)))
    print("%-9s %6s %5s %5s %6s %6s %6s %5s %9s %8s" % ("stamp", "boots", "read", "zero", "fault", "rings", "armed",
                                                         "idle", "restarts", "unknown"))
    for k in sorted(rows, key=lambda k: (k == "all", k)):
        r = rows[k]
        print("%-9s %6d %5d %5d %6d %6d %6d %5d %9d %8d" % (k, r["boots"], r["read"], r["zero"], r["fault"],
                                                              r["rings"], r["armed"], r["idle"], r["restarts"], r["unknown"]))
    print("(zero: counted as no restart — inferred from the fault count, its ring was not saved; unknown: unread, or a"
          " fault boot whose ring was not saved — never counted as clean)")
    return 0


def _one_boot(ctx, B, C, F, con, sid, tag, k, out):
    """Reboot one radio, wait out the boot window, read `fault` and the ring; out[(sid, k)] = result (None = unread)."""
    try:
        C.reboot(sid, ctx, keep_fh=True)
        n, last = F.boot_faults(B, sid)
        cmds = list(F.BOOT_EVENT_CMDS) if n != 0 else ["sct ring"]   # a fault boot, or an unreadable count, keeps it all
        _, text = con.capture(ctx, sid, cmds, 60, 8, "ring_%s_%02d.txt" % (tag, k))
        r = classify(ring_of(text))
        r["faults"], r["last"] = n, last
        if r["restart"]:                         # clear a wedge before this radio's next boot (#279), and prove it
            _, rail = con.capture(ctx, sid, RAIL_CYCLE, 60, 8, "rail_%s_%02d.txt" % (tag, k))
            r["recovered"] = SCT_OK in rail
        out[(sid, k)] = r
    except Exception as e:                       # a radio that did not come back is an unread boot, said so
        ctx.log("  %s boot %d: NOT READ (%s)" % (tag, k, e))
        out[(sid, k)] = None


def run(ctx, args):
    import benchctl as B
    import _common as C
    import flash as F
    import con
    who = args.get("who", "all")
    n = max(1, min(N_MAX, int(args.get("n", "10"))))
    expect = args.get("expect", "any")
    if expect not in ("any", "idle", "noidle"):
        ctx.log("bootarm: expect=%r — one of any, idle, noidle" % expect); return 1
    ids = list(B.bench_ids())
    if who == "all":
        pick = ids
    else:
        tags = [t.strip() for t in who.split(",") if t.strip()]
        bad = [t for t in tags if C.by_tag(t) is None]
        if bad:
            ctx.log("bootarm: %s not a bench radio — one of %s" % (", ".join(bad), " ".join(t for t, _ in ids))); return 1
        pick = [(t, C.by_tag(t)) for t in tags]
    ctx.log("bootarm: %d cycle(s) x %s, expect=%s (BOOT_WINDOW_S=%d)" % (n, " ".join(t for t, _ in pick), expect,
                                                                      F.BOOT_WINDOW_S))
    out, t0, dropped = {}, time.time(), set()
    for k in range(1, n + 1):
        live = [(tag, sid) for tag, sid in pick if sid not in dropped]
        if not live:
            ctx.log("  every radio dropped — stopping at cycle %d" % k); break
        th = [threading.Thread(target=_one_boot, args=(ctx, B, C, F, con, sid, tag, k, out), daemon=True)
              for tag, sid in live]
        for t in th: t.start()
        for t in th: t.join(240)
        for (tag, sid), t in zip(live, th):
            if t.is_alive():                     # still driving that serial: a second driver must never join it (R-B1)
                ctx.log("  %s boot %d: still running after 240 s — dropped from the remaining cycles" % (tag, k))
                dropped.add(sid)
        for tag, sid in live:
            r = out.get((sid, k))
            ctx.log("  boot %2d/%d %-3s %s" % (k, n, tag, "NOT READ" if r is None else
                    "arm=%s idle=%s restart=%s faults=%s%s%s" % (
                        "yes" if r["arm"] else "NO", "yes" if r["idle"] else "no", "YES" if r["restart"] else "no",
                        r["faults"], "" if not r["faults"] else " last=%s" % r["last"],
                        "" if not r["restart"] else (" -> rail cycle: SCT %s" % (
                            SCT_OK if r.get("recovered") else "NOT RECOVERED (dropped)")))))
            if r is not None and r["restart"] and not r.get("recovered"):
                dropped.add(sid)
        ctx.log("  cycle %d/%d done at +%.0f s" % (k, n, time.time() - t0))
    ctx.log("bootarm SUMMARY (per radio: boots, armed, idle, restarts, fault boots):")
    allb = []
    for tag, sid in pick:
        bs = [out.get((sid, k)) for k in range(1, n + 1) if (sid, k) in out]   # a dropped radio's later cycles never ran
        allb += bs
        g = [b for b in bs if b]
        ctx.log("  %-3s boots=%d armed=%d idle=%d restarts=%d faultboots=%d unread=%d" % (
            tag, len(bs), sum(b["arm"] for b in g), sum(b["idle"] for b in g), sum(b["restart"] for b in g),
            sum(1 for b in g if b["faults"]), len(bs) - len(g)))
    ok, why = verdict(allb, expect)
    if dropped:
        ok = False; why.append("%d radio(s) dropped (not recovered by the rail cycle, or still running): %s" % (
            len(dropped), " ".join(t for t, s_ in pick if s_ in dropped)))
    ctx.log("bootarm: %s%s" % ("PASS" if ok else "FAIL — ", "; ".join(why)))
    return 0 if ok else 1


def _selftest():
    """classify() on ring shapes taken from real boots, and verdict() on every refusal; plus two wrong classifiers that
    the fixtures must reject (R-C3: a fixture set that a wrong rule also passes proves nothing)."""
    def ring(seq):
        return "hpi ring: boot=3 recs=942/942\n" + "".join("%d 4 %s %s\n" % (i, t, b) for i, (t, b) in enumerate(seq))
    arm = [("f", "2d"), ("O", "84"), ("E", "2d"), ("I", "84"), ("F", "2d"), ("f", "79"), ("F", "79"), ("f", "10")]
    # a 2026-12-08 wedged flash boot, abridged: probe, 2d/79/10, then the SCT's 17 01 and the firmware's U marker
    wedged = ring([("f", "30"), ("F", "30")] + arm + [("I", "20"), ("I", "17"), ("I", "01"), ("F", "17"), ("U", "01")])
    clean = ring([("f", "30"), ("F", "30")] + arm + [("F", "10"), ("f", "10"), ("F", "10"), ("f", "70")])
    # the real boot shape: the analog fields (1a 80, 18 01, 19, 77 — they START the receiver) BEFORE the probe
    oldtail = ring([("f", "1a"), ("f", "18"), ("f", "19"), ("f", "77"), ("f", "30"), ("F", "30")] + arm + [("F", "10")])
    fixed = ring([("f", "30"), ("F", "30"), ("f", "19"), ("F", "19"), ("f", "18"), ("F", "18"), ("f", "1a"),
                  ("F", "1a")] + arm + [("F", "10")])
    noarm = ring([("f", "30"), ("F", "30")])
    # a NAK is field 17 too: an `F 17` with no U marker is not a restart
    nak = ring([("f", "30")] + arm + [("F", "17"), ("F", "10")])
    want = {"wedged": (wedged, {"arm": True, "idle": False, "restart": True}),
            "clean": (clean, {"arm": True, "idle": False, "restart": False}),
            "oldtail": (oldtail, {"arm": True, "idle": False, "restart": False}),
            "fixed": (fixed, {"arm": True, "idle": True, "restart": False}),
            "noarm": (noarm, {"arm": False, "idle": False, "restart": False}),
            "empty": ("", {"arm": False, "idle": False, "restart": False}),
            "nak": (nak, {"arm": True, "idle": False, "restart": False})}
    bad = ["classify(%s) = %s, want %s" % (k, classify(r), w) for k, (r, w) in want.items() if classify(r) != w]
    # a fault boot's capture: the tape dump ahead of the ring holds ring-shaped lines, including a U after a 2d
    multi = ("=== fault\nfaults this session: 12   last=E-0202\n=== sct tape dump 0 2880\n"
             + ring([("f", "2d"), ("U", "01")]).split("\n", 1)[1] + "=== sct ring\n" + clean)
    if classify(ring_of(multi)) != want["clean"][1]:
        bad.append("ring_of(multi) did not isolate the ring section: %s" % classify(ring_of(multi)))
    if classify(multi) == want["clean"][1]:
        bad.append("the multi fixture does not separate the ring section from the tape dump")
    if ring_of(clean) != clean:
        bad.append("ring_of(one-command capture) changed the text")

    # two wrong rules the fixtures must reject
    def idle_anywhere(r):                       # counts the boot's analog fields (before the probe) as the idle
        recs = [(t, b.lower()) for t, b in REC.findall(r or "")]
        i = next((i for i, (t, b) in enumerate(recs) if t == "f" and b == "2d"), None)
        return i is not None and any(t == "f" and b in IDLE_FIELDS for t, b in recs[:i])
    if not idle_anywhere(oldtail) or idle_anywhere(oldtail) == want["oldtail"][1]["idle"]:
        bad.append("the oldtail fixture does not separate 'idle after the probe' from 'idle anywhere before the 2d'")

    def restart_on_f17(r):                      # reads any field-17 frame as a restart
        return bool(re.search(r"^\d+ \d+ F 17", r or "", re.M))
    if restart_on_f17(nak) == want["nak"][1]["restart"]:
        bad.append("the nak fixture does not separate a NAK (F 17) from a restart (U)")

    b = lambda **kw: dict({"arm": True, "idle": False, "restart": False, "faults": 0}, **kw)
    cases = [([b(), b()], "any", True), ([b(), b(restart=True)], "any", False), ([b(), None], "any", False),
             ([b(arm=False)], "any", False), ([], "any", False), ([b(idle=True)], "idle", True),
             ([b(idle=True), b()], "idle", False), ([b()], "noidle", True), ([b(idle=True)], "noidle", False),
             ([b(arm=False, idle=False)], "idle", False)]
    for boots, ex, w in cases:
        ok, why = verdict(boots, ex)
        if ok != w: bad.append("verdict(%s, %s) = %s %s, want %s" % (boots, ex, ok, why, w))
    if verdict([b(), b(restart=True)], "any")[0] == verdict([b(), b()], "any")[0]:
        bad.append("verdict cannot tell a restart from a clean set")
    # the flash-boot tally: one run with each boot-check shape, the fault boots' rings from the fixtures above
    log = ("10:18:28 RUN flash args={'who': 'm3', 'bin': 'monitor_1acaa127.bin', 'stamp': '1acaa127'} -> runs/x\n"
           "10:18:34   FAULT RING a1a1a1a1 saved before flash: 0 since boot -> faults-a1a1a1a1-101834-flash.txt\n"
           "10:21:24   a1a1a1a1: boot check — 0 faults since the flash boot\n"
           "10:22:00   b2b2b2b2: boot check — `fault` UNREADABLE (not zero)\n"
           "10:23:00   ⚠ c3c3c3c3: 379 FAULT(S) SINCE THE FLASH BOOT (last=0101) — the silent-SCT shape\n"
           "10:24:00   ⚠ d4d4d4d4: 12 FAULT(S) SINCE THE FLASH BOOT (last=0403) — the silent-SCT shape\n"
           "10:25:00   ⚠ e5e5e5e5: 3 FAULT(S) SINCE THE FLASH BOOT (last=0202) — the silent-SCT shape\n"
           "10:26:00   FAULTS c3c3c3c3: 379 since boot (no preflight baseline — per-run delta UNKNOWN)\n")
    saved = {"c3c3c3c3": wedged, "d4d4d4d4": multi}     # d4d4d4d4: a tape dump with a U after a 2d AHEAD of a clean
                                                        # ring (only ring_of keeps it clean); e5e5e5e5's was not saved
    stamp, boots = flash_boots(log, saved.get)
    rows = tally_rows([(stamp, boots), ("44781ecd", [])])
    wantrow = {"boots": 5, "read": 4, "zero": 1, "fault": 3, "rings": 2, "armed": 2, "idle": 0, "restarts": 1,
               "unknown": 2}
    if stamp != "1acaa127" or rows.get("1acaa127") != wantrow or rows.get("all") != wantrow:
        bad.append("flash tally: stamp %s rows %s, want 1acaa127 %s" % (stamp, rows, wantrow))
    # a wrong rule the fixture must reject: every fault boot is a restart
    if sum(1 for b in boots if b["faults"]) == wantrow["restarts"]:
        bad.append("the flash fixture does not separate a fault boot from a restart")
    print("bootarm selftest:", "PASSED" if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else _tally_main(sys.argv) if "--tally" in sys.argv else 0)

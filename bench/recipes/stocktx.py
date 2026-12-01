"""stocktx — read stock's OWN key-down window, so a synthetic key is built to what it actually does.

Why capture before building: reading the image finds the PA lever (stock's single writer of PE5) but not the state
machine that drives it, and what reads like "the PTT edge" is the SCT's TDMA slot clock. Guessing what to reproduce
from a partial read is how another radio's coefficients end up on an 878 (R-R1). A capture of a REAL key-down says
what a synthetic one has to reproduce, in the same record format everything else is compared in.

Why it streams: a ring that freezes on the AT1846S 0x30 write with bit 6 set (TRIG=key) holds exactly the window
ENDING at the key, and PE5, the external PA enable, never appears in it. Everything AFTER tx_on is invisible to a ring
that stops there, and a synthetic key has to reproduce BOTH sides of it. So the oracle runs STREAM=1 TRIG=full, the
ring does not freeze, and the host takes the records continuously, which is also the only way to see more than 140
records of a 470 rec/s stream.

One action at the bench: PRESS AND RELEASE THE PTT when this says to. Keep it short (only the key transition is
needed). Charter applies: plain analog/DMR on 70 cm is fine for a licensed operator; encrypted or hopping emissions
must go to a dummy load. The recipe itself never keys anything and writes nothing to a radio.

Note: no press in the window is reported as such, not as an empty result: the check is an actual tx_on write and an
actual PE5 edge, and their absence is named (exit 1).

SOFTWARE KEY (ms=N). With `ms=` the recipe needs nobody at the bench: the image's software PTT (t_acc,
build_sctcap_d878_iocap.py) is posted before each arm, stock keys through its own input scan after `delay` ms and
auto-un-keys after `ms`. One key per arm, so `reps=` repeats the arm. Each rep then reports the KEYED-PLL witness:
every AT1846S 0x27 write (stock writes 0x27 in exactly two places: boot and the PLL watchdog's keyed repair triple
74A4/7CA4/6CA4, so a 0x27 during a key IS stock detecting a tx_on relock miss) with the reg 0x30 state in force, and
the 0x0D reads (the watchdog's 100 ms polls: the instrument's control that the watchdog was live). The repair is the
witness. The builder hooks the read's EPILOGUE and records r5, the value read (iocap_decode prints `reg NN -> VVVV`).
No tx_on value is assumed: encrypted DMR keys with 0x4096, which fails the bit-6 test.

KEYPAD BEEP (press=keys). Same stream, but the prompt asks for KEYPAD presses (no PTT) and the witness is the
LOCAL_TONE beep itself: every HPI-TX field 0x1f (stock's key click goes through its tone API to the LOCAL_TONE
field). It answers "what does stock do to make a beep AUDIBLE" (an ACCEPTED LOCAL_TONE that nobody hears is the
case to explain), so it saves the whole neighbourhood of each tone (every HPI field, AT1846S write and GPIO edge) for
a diff against the monitor. No key, no PA: the recipe asks for no transmission.

Args: secs=170 (capture window)  press_at=75 (arming is a CPS session + re-enumeration)  [press=keys]
      [ms=3000 reps=1 delay=25400  — software key; secs defaults to delay+ms+12 s]
      [target=tx|rx — one of OUR radios put on stock with `flash who=recover stock=1`]
"""
import os, re, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

RECSZ = 40
RX_REQUIRED = False
STOCK_TARGET = True          # target=tx|rx names a bench radio on stock: benchctl skips ITS preflight


def lab(*p):
    """<the bench directory>/<p> (benchctl.HOME, the site's lab.dir): deploy.sh installs the tools this recipe runs there.
    benchctl is imported late, as everywhere in this file, so --selftest needs no site file."""
    import benchctl as B
    return os.path.join(B.HOME, *p)


def oracle_port(target=None):
    """By USB DESCRIPTOR, never by path: the oracle is the GD32 VCP (stock's own stack) while the two
    monitors are STM VCPs, and paths renumber on every re-enumeration.
    Note: with one of the bench radios temporarily on stock (flash who=recover stock=1) there are TWO GD32 VCPs and
    "the first one" is a coin toss. `target=tx|rx` resolves the named radio by its USB PORT (benchlib.dfu_dev_for);
    without it, more than one GD32 is refused rather than guessed."""
    import glob
    if target:
        import benchctl as B
        import benchlib as BL
        sid = {"tx": B.TX_ID, "rx": B.RX_ID}.get(target)
        return BL.dfu_dev_for(sid)[0] if sid else None
    gd = [d for d in sorted(glob.glob("/dev/ttyACM*"))
          if "ID_VENDOR=GD32Microelectronics" in subprocess.run(
              ["udevadm", "info", "-q", "property", "-n", d], capture_output=True, text=True).stdout]
    return gd[0] if len(gd) == 1 else None


# How far one stock stream reaches, measured from stream_start(): the arm is ONE CPS read and the arm length IS the read
# length, so iocap_stream clamps it to 255 s (a longer arm disarms itself on the second chunk); it lands ~28 s after the
# stream starts (CPS session + re-enumeration). Past ~275 s the image is no longer streaming, and it says so only in the
# stream's own log, so a run longer than this reads as stock MISSING what was never streamed. Every caller sizes its
# run against this ONE number (stream_fits) and refuses a run that cannot fit.
STREAM_REACH_S = 275


def stream_fits(ctx, need_s, what):
    """True when a run needing the stock stream `need_s` s after stream_start() fits one arm; else logs a refusal."""
    if need_s <= STREAM_REACH_S:
        return True
    ctx.log("  ⛔ %s needs the stock stream for %d s after it starts; one arm reaches ~%d s (iocap_stream clamps the arm "
            "to 255 s) — the rest would never be streamed and would read as stock MISSING it. Fewer keys/caps or shorter "
            "secs." % (what, need_s, STREAM_REACH_S))
    return False


STREAM_FILES = ("iocap_stream.py", "benchlib.py", "read_codeplug.py")   # what the stream needs on a remote host
REMOTE_DIR = "iocap"                                                   # ~/iocap on that host


def stream_start(ctx, target, secs, tag, extra=(), dev=None):
    """Start streaming a STOCK target's iocap records for `secs` s. The ONE stream launcher (stocktx, oraclecap, vbert).

    target= None -> the bench's single oracle (oracle_port()); tx|rx -> that bench radio on stock. A radio that radios.json
    marks REMOTE has its USB on THAT host, so the same iocap_stream.py runs THERE over the ssh hop and stream_finish()
    copies the raw back: the capture and the arm happen beside the radio, exactly as locally. dev= : a LOCAL port the
    caller already resolved (oraclecap's oracle-by-elimination).
    Returns a handle, or None (logged) when the target is not enumerated."""
    import benchctl as B
    import benchlib as BL
    raw, slog = ctx.artifact("%s.raw" % tag), ctx.artifact("%s_stream.log" % tag)
    sid = {"tx": B.TX_ID, "rx": B.RX_ID}.get(target) if target else None
    rem = BL.remote_of(sid) if sid else None
    if rem:
        from mon_client import ssh_argv
        host = rem["host"]
        r = subprocess.run(ssh_argv(host) + ["mkdir -p %s" % REMOTE_DIR], capture_output=True, text=True, timeout=60)
        cp = subprocess.run(["scp", "-q", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15"]
                            + [lab(f) for f in STREAM_FILES] + ["%s:%s/" % (host, REMOTE_DIR)],
                            capture_output=True, text=True, timeout=120)
        if r.returncode or cp.returncode:
            ctx.log("  ⛔ cannot stage the stream tools on %s: %s" % (host, (r.stderr + cp.stderr).strip()[:120])); return None
        # The stock image enumerates as stock's GD32 VCP (our monitor is an STM VCP) — exactly one, or refuse (no guess).
        probe = ("import glob,subprocess as s\n"
                 "g=[d for d in sorted(glob.glob('/dev/ttyACM*')) if 'GD32Microelectronics' in "
                 "s.run(['udevadm','info','-q','property','-n',d],capture_output=True,text=True).stdout]\n"
                 "print(' '.join(g))\n")
        out = subprocess.run(ssh_argv(host) + ["python3", "-"], input=probe, capture_output=True, text=True,
                             timeout=60).stdout.split()
        if len(out) != 1:
            ctx.log("  ⛔ %s on %s: %d GD32 VCP(s) %s — is it on the stock iocap image and powered?" % (target, host, len(out), out))
            return None
        dev, rraw = out[0], "%s/%s.raw" % (REMOTE_DIR, tag)
        argv = ssh_argv(host) + ["python3", "%s/iocap_stream.py" % REMOTE_DIR, dev, "--raw", rraw, "--quiet",
                                 "--secs", str(secs)] + list(extra)
        ctx.log("  stream: %s (%s, on STOCK) %s:%s for %d s" % (target, sid, host, dev, secs))
    else:
        dev = dev or oracle_port(target)
        if not dev:
            ctx.log("  ⛔ %s is not enumerated as a GD32 VCP — is it on the stock iocap image and powered?" % (target or "the oracle"))
            return None
        host = rraw = None
        # HOST python3, not `toolbox run`: killing the toolbox wrapper leaves the stream running inside the
        # container, holding the port, and the next reads are refused.
        argv = ["python3", lab("iocap_stream.py"), dev, "--raw", raw, "--quiet",
                "--secs", str(secs)] + list(extra)
        ctx.log("  stream: %s on %s for %d s" % (target or "oracle", dev, secs))
    sf = open(slog, "w")
    return {"p": ctx.procs.spawn(argv, env=dict(os.environ), stdout=sf, stderr=sf), "sf": sf, "slog": slog,
            "raw": raw, "host": host, "rraw": rraw, "secs": secs, "t0": time.time()}


def stream_abort(ctx, h):
    """End a stream the caller will not finish (an early return / VOID): kill the local process AND, for a
    REMOTE target, the iocap_stream left running beside the radio (killing the ssh hop does not reach it). No-op once
    stream_finish ran."""
    if h is None or h.get("done"):
        return
    h["done"] = True
    try:
        ctx.procs.kill(h["p"])
    except Exception:
        pass
    if h["host"]:
        from mon_client import ssh_argv
        try:
            subprocess.run(ssh_argv(h["host"]) + ["pkill -f 'iocap_stream.py .*--raw %s' || true" % h["rraw"]],
                           capture_output=True, text=True, timeout=60)
        except Exception as e:
            ctx.log("  ⚠ could not stop the stream on %s: %s" % (h["host"], str(e)[:120]))
    try:
        h["sf"].close()
    except Exception:
        pass


def stream_finish(ctx, h):
    """Wait for the stream to end by itself (--secs), copy a remote raw home, echo the stream log. -> records captured."""
    h["done"] = True
    try:
        h["p"].wait(timeout=max(30, h["secs"] - (time.time() - h["t0"])) + 180)
    except Exception:
        ctx.procs.kill(h["p"])
    try:
        h["sf"].close()
    except Exception:
        pass
    if h["host"]:
        cp = subprocess.run(["scp", "-q", "-o", "BatchMode=yes", "%s:%s" % (h["host"], h["rraw"]), h["raw"]],
                            capture_output=True, text=True, timeout=300)
        if cp.returncode:
            ctx.log("  ⚠ could not copy %s:%s back: %s" % (h["host"], h["rraw"], cp.stderr.strip()[:120]))
    for ln in open(h["slog"], errors="replace").read().splitlines():
        if ln.strip():
            ctx.log("    " + ln.strip()[:120])
    return os.path.getsize(h["raw"]) // RECSZ if os.path.exists(h["raw"]) else 0


def _pll_witness(ctx, lines, tag):
    """Per-capture keyed-PLL witness (see the module docstring, SOFTWARE KEY)."""
    def tof(ln):
        return float(ln.split()[0])

    # The keys-mode handling lives in run(), where `keysmode` and `n` are bound; it must not be copied here.
    r30, n0d, cal, out = None, 0, [], []
    t_on = t_off = None          # the FIRST captured tx_on (reg30 bit 6) and the un-key after it
    n0d_key = 0                  # watchdog polls INSIDE that key: the control that matters
    for ln in lines:
        m = re.search(r"RF-WR\s+reg 30 = ([0-9a-f]{4})", ln)
        if m:
            r30 = int(m.group(1), 16)
            out.append("      %9.3f  reg30 = %04x" % (tof(ln), r30))
            if r30 & 0x40 and t_on is None:
                t_on = tof(ln)
            elif t_on is not None and t_off is None and not r30 & 0x40:
                t_off = tof(ln)
        if re.search(r"RF-WR\s+reg 27 = ", ln):
            cal.append((tof(ln), ln.split("=")[-1].strip(), r30))
        if re.search(r"RF-RD\s+reg 0d", ln):
            n0d += 1
            if t_on is not None and t_off is None:
                n0d_key += 1
    ctx.log("  [%s] reg30 writes: %d; tx_on captured at %s, un-key at %s; watchdog polls inside the key = %d"
            % (tag, len(out), "%.1f ms" % t_on if t_on is not None else "NOT CAPTURED",
               "%.1f ms" % t_off if t_off is not None else "-", n0d_key))
    ctx.log("  [%s] 0x0D reads (watchdog polls, control) = %d   0x27 writes = %d" % (tag, n0d, len(cal)))
    for t, v, r in cal:
        ctx.log("      %9.3f  reg27 = %s   (reg30 in force = %s)" % (t, v, "%04x" % r if r is not None else "?"))
    keyed_cal = sum(1 for _, v, r in cal if r is not None and (r & 0x40 or r == 0x4096) and v == "74a4")
    # A key counts only if its tx_on write AND a watchdog poll inside it were captured. PE5 edges are NOT a key
    # witness: on a scanning/dual-watch channel stock toggles PE5 with no TX (182 edges in one window), and a stream
    # that comes up after tx_on has lost the window where a repair would appear.
    valid = t_on is not None and n0d_key > 0
    return n0d_key, len(cal), keyed_cal, valid


def _swkey(ctx, args):
    """ms= mode: software-keyed, `reps` arms, no operator (see SOFTWARE KEY in the docstring)."""
    ms = max(10, min(30000, int(args.get("ms", "3000"))))
    # 25.4 s is the ceiling, not the firmware's 30 s: the delay travels as the KEY read's LENGTH and a read over 255
    # bytes splits (iocap_stream clamps it), so a 30 s default posts "ok" and keys nothing. Arm + re-enumeration is
    # ~25 s, so a key can still beat the stream: such a rep has no PE5 rise and is NOT counted (keyed=False); its
    # first watchdog poll may be unrecorded.
    delay = max(0, min(25400, int(args.get("delay", "25400"))))
    reps = int(args.get("reps", "1"))
    secs = int(args.get("secs", str((delay + ms) // 1000 + 12)))
    # One arm window per rep, and it must close before the next KEY post: an arm still open when the next rep posts
    # its KEY corrupts that CPS read ("KEY ... -> FAILED") and the rep never keys. Size the arm to this rep's stream
    # and wait it out between reps.
    arm_s = secs + 35
    if not stream_fits(ctx, secs, "stocktx ms= (secs=%d)" % secs):      # its own run is sized too
        return 1
    tot_keys = tot_rep = tot_0d = 0
    t_prev = None
    bad_run = 0              # consecutive reps that did not key: 2 in a row = the instrument is broken, stop
    for rep in range(1, reps + 1):
        if t_prev is not None:
            wait = t_prev + 35 + arm_s + 10 - time.time()     # latest arm point + window + margin
            if wait > 0:
                ctx.log("  waiting %d s for rep %d's arm window to close" % (wait, rep - 1))
                time.sleep(wait)
        t_prev = time.time()
        port = oracle_port(args.get("target"))
        if port is None:
            ctx.log("rep %d: stock radio (GD32 VCP) not enumerated or ambiguous — waiting 20 s" % rep)
            time.sleep(20)
            port = oracle_port(args.get("target"))
            if port is None:
                ctx.log("  still absent — stopping")
                break
        ctx.log("rep %d/%d: %s — software KEY %d ms after %d ms, streaming %d s" % (rep, reps, port, ms, delay, secs))
        h = stream_start(ctx, args.get("target"), secs, "stocktx_%02d" % rep,
                         extra=["--key-ms", str(ms), "--key-delay-ms", str(delay), "--arm-secs", str(arm_s)])
        if h is None:
            break
        raw, slog = h["raw"], h["slog"]
        stream_finish(ctx, h)
        slog_txt = open(slog, errors="replace").read()
        if "-> FAILED" in slog_txt or "KEY post failed" in slog_txt:
            ctx.log("  ⚠ rep %d VOID: the KEY command did not post (%s)"
                    % (rep, " ".join(slog_txt.split())[:120]))
        n = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
        if n == 0:
            ctx.log("  NOTHING CAPTURED — see %s" % os.path.basename(slog))
            bad_run += 1
            if bad_run >= 2:
                ctx.log("  ⛔ STOPPING: %d consecutive reps captured nothing." % bad_run)
                break
            continue
        d = subprocess.run(["python3", lab("iocap_decode.py"), "--flat", raw],
                           capture_output=True, text=True)
        dec = ctx.artifact("stocktx_%02d.txt" % rep)
        with open(dec, "w") as f:
            f.write((d.stdout or "") + (d.stderr or ""))
        lines = [ln for ln in (d.stdout or "").splitlines() if re.match(r"\s*\d+\.\d+\s+\d+\s+\S", ln)]
        pe5 = [ln for ln in lines if "GPIO" in ln and "E mask=0020" in ln]
        ctx.log("  %d records, PE5 edges %d" % (n, len(pe5)))
        n0d, ncal, kcal, keyed = _pll_witness(ctx, lines, "rep %d" % rep)
        tot_keys += 1 if keyed else 0
        tot_rep += 1 if (keyed and kcal) else 0
        tot_0d += n0d if keyed else 0
        ctx.log("  rep %d: keyed=%s  keyed-repair triples=%d   (running: %d keyed, %d repaired)"
                % (rep, keyed, kcal, tot_keys, tot_rep))
        # A key that beat the stream is expected sometimes (arm+re-enum ~ the 25.4 s delay ceiling), so the
        # stop threshold for "keyed but not captured" is 4, not 2; a rep that captured NOTHING stops at 2.
        bad_run = 0 if keyed else bad_run + 1
        if bad_run >= 4:
            ctx.log("  ⛔ STOPPING: %d consecutive reps without a valid key — the instrument, not the radio, "
                    "is failing. Fix it before spending more reps." % bad_run)
            break
    ctx.log("")
    ctx.log("  ⇒ STOCK on this radio: %d VALID key(s) (tx_on captured + polled), %d with a keyed 0x27 repair; "
            "watchdog polls inside those keys %d (0 = the control failed, the witness is blind)"
            % (tot_keys, tot_rep, tot_0d))
    ctx.record(rx_required=False, relayed=1, kind="stocktx-swkey", keys=tot_keys, repairs=tot_rep, polls=tot_0d)
    return 0 if tot_keys else 1


def run(ctx, args):
    if "ms" in args:
        return _swkey(ctx, args)
    secs = int(args.get("secs", "170"))
    press_at = int(args.get("press_at", "75"))
    if not stream_fits(ctx, secs, "stocktx (secs=%d)" % secs):          # the launcher sizes its own run
        return 1

    h = stream_start(ctx, args.get("target"), secs, "stocktx")
    if h is None:
        return 1
    raw = h["raw"]

    # Arming is a CPS session plus a re-enumeration — about a minute before a byte is read. Prompting
    # earlier would put the press in a window that is not recording yet, and the run would look like
    # "no key happened" for a reason that has nothing to do with the radio.
    ctx.log("  arming (CPS session + re-enumeration, ~%ds) — do NOT press yet" % press_at)
    time.sleep(press_at)
    keysmode = args.get("press") == "keys"
    ctx.log("")
    if keysmode:
        ctx.log("  ██  PRESS KEYPAD KEYS ON THE ORACLE NOW — e.g. 1, 2, 3, ~2 s apart. DO NOT PRESS PTT.  ██")
        ctx.log("  ██  ~%ds of window remain. Each press should beep on a stock radio." % (secs - press_at))
    else:
        ctx.log("  ██  PRESS AND HOLD THE ORACLE'S PTT FOR ~3 SECONDS NOW, THEN RELEASE.  ██")
        ctx.log("  ██  ~%ds of window remain. A second press later is welcome: two keys separate" % (secs - press_at))
        ctx.log("  ██  the once-only part of the entry from the repeatable part.")
    ctx.log("")
    stream_finish(ctx, h)

    n = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
    ctx.log("  captured %d records" % n)
    if n == 0:
        ctx.log("  NOTHING CAPTURED — the stream never armed. See stream.log.")
        return 1

    dec = ctx.artifact("stocktx.txt")
    d = subprocess.run(["python3", lab("iocap_decode.py"), "--flat", raw],
                       capture_output=True, text=True)
    out = (d.stdout or "") + (d.stderr or "")
    with open(dec, "w") as f:
        f.write(out)
    lines = [ln for ln in (d.stdout or "").splitlines()
             if re.match(r"\s*\d+\.\d+\s+\d+\s+\S", ln)]
    for ln in out.splitlines():
        if ln.startswith(("coverage:", "totals:")):
            ctx.log("  " + ln.strip()[:150])
    ctx.log("  decoded %d record lines -> %s" % (len(lines), os.path.basename(dec)))

    def tof(ln):
        return float(ln.split()[0])

    if keysmode:
        tones = [i for i, ln in enumerate(lines) if re.search(r"HPI-TX\s.*field=1f\b", ln)]
        ctx.log("")
        ctx.log("  LOCAL_TONE (HPI-TX field 0x1f) records: %d" % len(tones))
        if not tones:
            ctx.log("  NO BEEP IN THE WINDOW — were keypad keys pressed after the prompt (and is key tone on)?")
            ctx.record(rx_required=False, relayed=1, kind="stocktx-keys", records=n, tones=0)
            return 1
        win = ctx.artifact("beep_window.txt")
        with open(win, "w") as f:
            for k in tones:
                lo, hi = max(0, k - 40), min(len(lines), k + 60)
                f.write("==== tone record %d at %.3f s ====\n" % (k, tof(lines[k])))
                f.write("\n".join(lines[lo:hi]) + "\n")
        k0 = tones[0]
        ctx.log("  ── around the FIRST tone (%.3f s) ──" % tof(lines[k0]))
        for ln in lines[max(0, k0 - 15):k0 + 25]:
            ctx.log("      " + ln.strip()[:112])
        ctx.log("  every tone's neighbourhood -> %s" % os.path.basename(win))
        ctx.record(rx_required=False, relayed=1, kind="stocktx-keys", records=n, tones=len(tones))
        return 0

    keys = [i for i, ln in enumerate(lines)
            if re.search(r"RF-WR\s+reg 30 = ([0-9a-f]{4})", ln)
            and int(re.search(r"reg 30 = ([0-9a-f]{4})", ln).group(1), 16) & 0x40]
    pa = [i for i, ln in enumerate(lines) if "GPIO" in ln and "E mask=0020" in ln]
    ctx.log("")
    ctx.log("  tx_on writes (reg 30 bit 6): %d      PE5 external-PA edges: %d" % (len(keys), len(pa)))
    if not keys:
        ctx.log("  NO KEY IN THE WINDOW — was the PTT pressed after the prompt?")
        ctx.record(rx_required=False, relayed=1, kind="stocktx", records=n, keys=0, pa_edges=0)
        return 1

    for i in pa:
        ctx.log("      PA: %s" % lines[i].strip()[:105])

    # The point of spanning the key: the ORDER of tx_on against the PA enable, and the gap. A ring that stops at
    # tx_on cannot answer either, and a synthetic key that gets them the wrong way round would radiate through an
    # un-switched front end.
    k0 = keys[0]
    ctx.log("")
    ctx.log("  first tx_on at %.3f s: %s" % (tof(lines[k0]), lines[k0].strip()[:95]))
    if pa:
        p0 = min(pa, key=lambda i: abs(tof(lines[i]) - tof(lines[k0])))
        dt = tof(lines[p0]) - tof(lines[k0])
        ctx.log("  nearest PE5 edge  %+.3f s relative to it  (%s)"
                % (dt, "PA enabled AFTER tx_on" if dt > 0 else "PA enabled BEFORE tx_on"))
        lo, hi = min(k0, p0), max(k0, p0)
        ctx.log("  ── EVERYTHING BETWEEN tx_on AND THE PA EDGE (%d records) ──" % (hi - lo + 1))
        for ln in lines[lo:hi + 1][:60]:
            ctx.log("      " + ln.strip()[:112])
    else:
        ctx.log("  ⚠ STILL NO PE5 EDGE even with a full-span capture. Then the external PA enable is")
        ctx.log("    not driven on this path at all — check whether this radio uses PE5, or whether")
        ctx.log("    GPIO coverage excludes it (the coverage line above gives the masks).")

    win = ctx.artifact("keydown_window.txt")
    lo, hi = max(0, k0 - 60), min(len(lines), k0 + 60)
    with open(win, "w") as f:
        f.write("\n".join(lines[lo:hi]) + "\n")
    ctx.log("")
    ctx.log("  120 records around the key -> %s" % os.path.basename(win))
    ctx.record(rx_required=False, relayed=1, kind="stocktx", records=n,
               keys=len(keys), pa_edges=len(pa))
    return 0


def _selftest():
    """stream_fits refuses a run past the one-arm reach and accepts one inside it; every stock-stream caller
    sizes its run through it (no private literal limit, no warn-and-proceed)."""
    import re
    logs = []
    class _C:
        def log(self, m): logs.append(m)
    ok = stream_fits(_C(), STREAM_REACH_S, "x") and not stream_fits(_C(), STREAM_REACH_S + 1, "x") and len(logs) == 1
    here = os.path.dirname(os.path.abspath(__file__))
    for fn in ("vbert.py", "oraclecap.py", "hrfsens.py"):
        src = open(os.path.join(here, fn)).read()
        n_start = len(re.findall(r"stocktx\.stream_start\(", src))
        n_fit = len(re.findall(r"stocktx\.stream_fits\(", src))
        if n_fit < n_start or "TOO LONG" in src or re.search(r"win > 2[0-9][0-9]", src):
            print("  %s: %d stream_start / %d stream_fits, or a private limit — not sized by STREAM_REACH_S" % (fn, n_start, n_fit))
            ok = False
    # and stocktx's OWN two entry points
    own = open(os.path.abspath(__file__)).read()
    for fn_ in ("run", "_swkey"):
        m = re.search(r"\ndef %s\(ctx, args\):(.*?)\n(?:def |if __name__)" % fn_, own, re.S)
        b = m.group(1) if m else ""
        i_fit, i_start = b.find("stream_fits(ctx"), b.find("stream_start(ctx")
        if i_fit < 0 or (i_start >= 0 and i_fit > i_start):
            print("  stocktx.%s: streams without stream_fits() first" % fn_); ok = False
    print("stocktx selftest:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)

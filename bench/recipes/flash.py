"""flash — put a build on a radio and PROVE it took, under the bench lock.

WHY THIS IS A RECIPE AND NOT A SHELL SCRIPT
-------------------------------------------
A flash script with the expected stamp hardcoded fails silently in opposite directions: forget to edit it and a GOOD
flash is reported BAD; edit it wrong and a radio that never took the new firmware is reported FLASH-OK. The second is
worse: it puts an unknown build under a measurement. A flash must also hold the bench lock, or a run can start
against a radio that is mid-reboot (R-B1).

So: the stamp is an ARGUMENT and it is REQUIRED. The build under it is verified by reading `id` off
the radio after re-enumeration and matching the stamp, and a stamp containing `*` is refused outright:
a dirty-tree build cannot be traced to a commit (R-D1).

THREE PATHS, BECAUSE TWO KINDS OF IMAGE AND ONE BROKEN RADIO
------------------------------------------------------------
  who=tx|rx|m<i>|monitors   our monitor, via its own `dfu` self-flash (dfu_send.py). No buttons. The 512 KB
                       staging area at 0x08080000 bounds this path to images that fit it. m<i> is the site's member i
                       (as the run log tags it); monitors = EVERY member, since the radios of one net update together.
  who=oracle           a patched STOCK image (~936 KB). Too big for the staging area, so it goes over
                       the USB bootloader (flash_serial.py), which needs the radio held in update mode
                       by hand (PTT + top button at power-on) to START. Nothing is required AFTER the
                       transfer — the radio installs and reboots itself. The recipe checks it is
                       actually in the bootloader before writing anything, and verifies afterwards by
                       reading the iocap ring MAGIC back through the CPS window — the image's own
                       signature, rather than trusting the writer's exit code. `step=verify` re-runs
                       just that read; add `ringlen=<hex>` to read the WHOLE ring (a TRIG=boot capture)
                       into oracle_ring.bin — the builder prints the length.
                       `step=resume` RESTARTS a frozen ring: ANY CPS read freezes it (a consistent
                       snapshot), including this recipe's own verify read seconds after boot, so a
                       capture of something done LATER (e.g. stock's key beep, USB unplugged) needs this one
                       read of ARM_OFF 0x0700F000 first: it clears `frozen`. Then do the thing, then
                       `step=verify ringlen=…` to dump.

  who=recover          a monitor whose self-flash died and left the radio in the GD32 bootloader:
                       the app region is incomplete so the app never starts, `dfu` has nothing to
                       answer it, and a power-cycle does not clear it. Goes over the bootloader like
                       the oracle, but is proven by the same `id` stamp read-back as a normal flash.
                       Needs target=tx|rx, because the bootloader's serial is a fixed 000000010000
                       and cannot identify the radio.

  who=recover stock=1  the same bootloader write onto one of OUR radios, but of a patched STOCK image,
                       proven by its ring magic instead of an `id` stamp (to measure stock on the unit itself).
                       The oracle path cannot do this: it finds the oracle by ELIMINATING our radios' ports.
                       Restore with who=recover target=... bin=<monitor>. Warning: it overwrites the persisted
                       state (see run_recover).

  who=new              our MONITOR onto a radio that is NOT yet ours, held in the bootloader (a unit swap). Target =
                       the ONE GD32 in update mode (read-only probe of each; refuses unless exactly one); its new monitor id is discovered and
                       verified by `id` stamp, then logged for the site's members (or DMR_TX_ID/DMR_RX_ID).
Args: who=monitors|tx|rx|m<i>|oracle|recover|new   bin=<path on the bench host>   stamp=<build hash>
      [target=tx|rx  (who=recover)]   [stock=1 ack=wipes-config (who=recover)]   [magic=a11846c5]
      [both=1 (who=monitors, a build not yet verified on hardware)]
Never keys the PA. PASS (exit 0) = the image is proven to have landed (`id` stamp, or ring magic for a stock image).
"""
import os, re, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def _lab(*p):
    """<the bench directory>/<p> (benchctl.HOME, the site's lab.dir), where deploy.sh installs the flash tools.
    benchctl is imported late, as everywhere in this file, so --selftest needs no site file."""
    import benchctl as B
    return os.path.join(B.HOME, *p)


# A FAULT BUILD names its R-C3 defines in `id` (cmd_sys.inc.c cmd_id); the stamp line keeps its shape, so the check
# below is unchanged and this one SAYS so in the log. Pinned to the firmware by check_recipe_parsers. (Read from the
# reply as one space-joined line: the names run up to the next field, IDCODE.)
FAULT_RE = re.compile(r"FAULT BUILD \(an R-C3 A/B arm, NOT a release\): (.+?)\s*(?:IDCODE|$)")

RX_REQUIRED = False          # flashing does not involve the receiver's health
# A knob check must not gate a flash. Preflight verifies the RF knob DEFAULTS against the RUNNING firmware, but
# flashing REPLACES that firmware, so those knobs are about to cease to exist; across a rename the old firmware
# answers with usage text, the check reads that as "a previous run leaked this arm" and would refuse the very flash
# that installs the command. The one operation that can fix a radio must not be blocked by the state of the firmware
# it is replacing. Teardown and the PA-safe check below still run: those are safety, not measurement hygiene.
NO_PREFLIGHT = True

DFU_DONE = "resetting into the new firmware"


def _wait_enumerated(ctx, B, sid, secs=120):
    """Wait for an enumeration window; do not check once and give up.

    A radio whose app image is incomplete BOOT-LOOPS: it enumerates, crashes, resets, and enumerates
    again. A single-shot `resolve()` lands in a gap and reports NOT ENUMERATED, so the flash (the one
    operation that can FIX that radio) refuses to start, and the radio looks bricked when it is
    merely flapping. An impatient observer manufactures false failures (R-B7).

    Polls for up to `secs`, returning the port as soon as one appears."""
    port = B.resolve(sid)
    if port is not None:
        return port
    ctx.log("  %s: not enumerated right now — watching for up to %d s (a boot-looping radio "
            "appears and disappears; catch a window rather than giving up)" % (sid, secs))
    t0 = time.time()
    while time.time() - t0 < secs:
        time.sleep(1.0)
        port = B.resolve(sid)
        if port is not None:
            ctx.log("  %s: appeared after %.0f s -> %s" % (sid, time.time() - t0, port))
            return port
    return None


def _monitor_flash(ctx, B, sid, binpath, stamp):
    port = _wait_enumerated(ctx, B, sid)
    if port is None:
        ctx.log("  %s: NOT ENUMERATED after the watch window — skipping" % sid)
        return False
    before = ""
    try:
        before = " ".join((B.mon(sid, "id", read_secs=12) or "").split())
    except Exception as e:
        before = "(no answer: %s)" % e
    m = re.search(r"build\s+(\S+)", before)
    ctx.log("  %s on %s: currently build %s" % (sid, port, m.group(1) if m else "?"))
    # Quiesce the radio before a long console transfer. A boot-armed radio runs radio_rx_service back-to-back
    # (90 ms windows, 15 ms chan_d_recv waits), including DURING a console command, and a 129-page DFU is the
    # longest console transfer there is. `dmr2 stop` costs nothing when the radio is already idle and removes the
    # competition when it is not.
    # Note: it is not the fix for intermittent DFU failures (random pages, "device reports readiness to read but
    # returned no data"): a quiesced radio failed the same way. The fix was in the radio: `dfu recv` bounding its
    # per-byte wait by an ITERATION COUNT (3,000,000 turns = minutes) left it stuck in recv after one lost byte and
    # broke the next two syncs; it has a real DFU_RX_MS deadline (dfu.inc.c).
    try:
        r = B.mon(sid, "dmr2 stop", read_secs=10) or ""
        ctx.log("  %s: quiesce before DFU -> %s" % (sid, " ".join(r.split())[:60] or "(no reply)"))
    except Exception as e:
        ctx.log("  %s: quiesce skipped (%s)" % (sid, str(e)[:40]))
    if m and m.group(1) == stamp:
        ctx.log("  %s: ALREADY on %s — flashing anyway so the result is unambiguous" % (sid, stamp))

    # The self-flash is intermittent (page 0 can return NO ACK and the identical command succeed on the immediate
    # retry), and a retry is safe here because the verify is real.
    # Note: a retry can only mask a failure if success is assumed, and it is not: the stamp is read back
    # off the radio after re-enumeration and must match, so a genuinely bad flash still fails, after N attempts
    # instead of one. That is the whole reason this is safe to automate, and it would not be if `dfu_send`
    # exiting 0 were the success criterion.
    # Bounded at 3: the observed failure recovers on the next attempt, so a run that needs more than
    # three is not flaky, it is broken, and should stop and say so.
    log = ctx.artifact("dfu_%s.log" % sid)
    # The fault ring is RAM: a flash reboots the radio and destroys it. Save it (whole, decoded) to this run's dir
    # first, with the same helper benchctl.mon() uses before a `reset` (one implementation, R-S5). It never blocks
    # the flash.
    B._note_wipe(sid, B.save_fault_ring(sid, "flash")[0])
    ATTEMPTS = 3
    out = ""
    for attempt in range(1, ATTEMPTS + 1):
        # Re-resolve the port every attempt. A failed/partial `dfu recv` drops the radio off USB and it comes back on
        # a DIFFERENT node, so a port resolved once before the loop is stale for every retry: dfu_send then dies
        # instantly on FileNotFoundError and the remaining attempts burn in seconds against a device that is merely
        # re-enumerating. A retry COUNT is not a timeout, and a retry against a stale handle is not a retry at all.
        if attempt > 1:
            t0 = time.time()
            while time.time() - t0 < 90:
                time.sleep(5)
                port = B.resolve(sid)
                if port is not None:
                    break
            if port is None:
                ctx.log("  %s: did not re-enumerate within 90 s — cannot retry. A power-cycle "
                        "clears a radio left mid-'dfu recv'." % sid)
                return False
            ctx.log("  %s: back on %s after %.0f s" % (sid, port, time.time() - t0))
        ctx.log("  %s: dfu_send %s%s ..."
                % (sid, os.path.basename(binpath),
                   "" if attempt == 1 else "  (attempt %d/%d)" % (attempt, ATTEMPTS)))
        rc, out = ctx.procs.run(["python3", "-u", _lab("dfu_send.py"),
                                 port, binpath, "--install"],
                                timeout=420, label="dfu_send %s" % sid)
        # EVERY attempt's output is kept, appended — the failing one is usually the interesting one,
        # and overwriting it with a later success would discard the only evidence of the fault.
        with open(log, "a") as f:
            f.write("=== attempt %d (rc=%s) ===\n%s\n" % (attempt, rc, out or ""))
        if rc is not None and DFU_DONE in (out or ""):
            break
        why = "TIMED OUT" if rc is None else "did not report the install (rc=%s)" % rc
        if attempt < ATTEMPTS:
            ctx.log("  %s: dfu_send %s — retrying once it is back on the bus" % (sid, why))
        else:
            ctx.log("  %s: dfu_send %s after %d attempts (log: %s)" % (sid, why, ATTEMPTS, log))
            ctx.log("      The radio may be left mid-'dfu recv'. A power-cycle clears it.")
            return False

    # Re-enumeration takes real time; a short wait here is how a good flash gets read as a dead radio.
    ctx.log("  %s: installed — waiting for USB to come back" % sid)
    return _verify_stamp(ctx, B, sid, stamp)


def _verify_stamp(ctx, B, sid, stamp):
    """Read `id` back off the radio and require the baked stamp to match.

    ONE implementation, shared by every write path (the monitor's own `dfu` self-flash AND the USB
    bootloader recovery below). This read-back IS the recipe's evidence — a writer's exit code is
    not — so it must not be copied per path, where one copy could quietly drift into trusting rc=0.
    """
    got = ""
    for _ in range(24):
        time.sleep(5)
        if B.resolve(sid) is None:
            continue
        try:
            got = " ".join((B.mon(sid, "id", read_secs=12) or "").split())
        except Exception:
            continue
        if "build" in got:
            break
    # Unsynced fallback before declaring failure. Every read above goes through B.mon(), which gates on
    # mon_client.sync() (`ping`/`pong`). A radio that has JUST REBOOTED is exactly the one most likely to fail that
    # gate while still answering a real command (it can return its full `id` UNSYNCED after `ping` returned silence),
    # and this is the one place a just-rebooted radio is always read. Without the fallback the flash would report
    # "NO `id` ANSWER — state UNKNOWN" on a radio that is running fine.
    # Note: this does NOT weaken the check: the stamp must still match. It only stops a healthy radio
    # being failed for not answering a ping.
    if "build" not in got:
        for _ in range(3):
            got = " ".join(B.mon_raw(sid, "id", read_secs=25).split())
            if "build" in got:
                ctx.log("  %s: answered UNSYNCED (the ping/pong gate was the obstacle, not the radio)"
                        % sid)
                break

    m = re.search(r"build\s+(\S+)", got)
    if not m:
        ctx.log("  %s: NO `id` ANSWER after the flash, synced OR unsynced — state UNKNOWN" % sid)
        return False
    if m.group(1) != stamp:
        ctx.log("  %s: *** STAMP MISMATCH — wanted %s, radio says %s ***" % (sid, stamp, m.group(1)))
        return False
    ctx.log("  %s: VERIFIED build %s" % (sid, stamp))
    fb = FAULT_RE.search(got)
    if fb:
        ctx.log("  %s: ⚠ FAULT BUILD — %s compiled in (an R-C3 A/B arm, NOT a release: flash a release build back after the arm)"
                % (sid, fb.group(1)))
    _mark_verified(stamp)          # this build has now proven itself on real hardware — see _canary_guard
    ctx.record(rx_required=False, radio=sid, action="flash", build=stamp, relayed=1, verified=True)
    try:
        _boot_event_check(ctx, B, sid)   # evidence of the FLASH boot, never a verdict on the flash itself
    except Exception as e:                # the install is verified; a failed evidence read must not undo that
        ctx.log("  %s: boot check could not run (%s) — the flash stands; read `fault` yourself" % (sid, e))
    return True


# The flash boot is where a boot-time fault happens, and this is the only moment its evidence exists. A few DFU boots
# in thirty raise codec E-0102 + SCT E-0202 5.6-18 s after the install, and on the large form (~94) every codec write
# then fails for the WHOLE boot until a soft reboot. The evidence is what the radio holds right then: the boot-armed
# SCT fault tape (.bss: a reset wipes it), the .noinit HPI ring (the next boot overwrites it), the persistent log and
# the boot-step timing. So the flash reads them itself, the moment it knows the boot raised anything, and says
# loudly that the radio is not fit to measure until rebooted. It does NOT reboot: an automatic reboot would hide the
# event from the run that follows (say it, do not paper over it).
BOOT_WINDOW_S = 20                  # the census's latest D fault is 18 s after boot; read after this, not before
BOOT_EVENT_CMDS = ("fault", "log", "audio bootstate", "sct tape", "sct tape dump 0 2880", "sct ring")


def _oracle_flash(ctx, B, binpath, magic):
    """The stock+iocap image, over the USB bootloader. The radio must ALREADY be in update mode."""
    import benchlib as BL
    dev, why = BL.oracle_dfu_dev([B.TX_ID, B.RX_ID])
    if dev is None:
        ctx.log("  oracle: cannot identify the oracle's port — %s" % why)
        ctx.log("          Refusing rather than guessing: with a monitor also in update mode, every")
        ctx.log("          GD32 device shows the SAME serial 000000010000 and picking one by order")
        ctx.log("          would write the stock image onto a monitor.")
        return False
    ctx.log("  oracle: identified on %s (%s) by elimination against our radios' ports"
            % (dev, BL.usb_port_of(dev)))
    if not _bootloader_write(ctx, binpath, "oracle", dev):
        return False
    return _oracle_verify(ctx, B, magic)


def _bootloader_write(ctx, binpath, tag, dev):
    """Write an image over the GD32 USB bootloader on the ALREADY-IDENTIFIED device `dev`.

    Returns True once the TRANSFER completed. Says nothing about WHICH image landed — the caller
    verifies (ring magic for the oracle, `id` stamp for a monitor).

    Note: this function does not choose the device, and must not. Every radio in update mode enumerates
    with the same fixed bootloader serial 000000010000, so "the first GD32 port" is a coin toss
    between the two monitors and the oracle (all three can be GD32 devices at once).
    Identification is by USB PORT and belongs to benchlib (dfu_dev_for / oracle_dfu_dev), where it
    can refuse when it is not certain. Passing the device in keeps that decision in one place.
    """
    probe = subprocess.run(["python3", _lab("flash_serial.py"),
                            "--probe", dev], capture_output=True, text=True, timeout=90)
    ptxt = (probe.stdout or "") + (probe.stderr or "")
    with open(ctx.artifact("%s_probe.txt" % tag), "w") as f:
        f.write(ptxt)
    # The handshake is the test, not the model string. flash_serial's own probe says a missing device-id is EXPECTED
    # on newer bootloader firmware ("newer update mode is silent"), and its flash() skips the model/hw check in
    # exactly that case. Requiring the model here would reject a radio that has already reported "update-mode
    # handshake OK (program)". Read the tool's verdict, not a substring of it.
    if probe.returncode != 0 or "update-mode handshake OK" not in ptxt:
        ctx.log("  %s: %s is NOT in update mode — refusing to write." % (tag, dev))
        ctx.log("          %s" % " ".join(ptxt.split())[:160])
        ctx.log("          Power it on holding PTT + the top orange/blue button until the LED")
        ctx.log("          flashes red, then re-run.")
        return False
    mm = re.search(r"model=.(D8[67]8UV)", ptxt)
    model = mm.group(1) if mm else None      # None -> let flash_serial apply its OWN default, so the
                                             # default lives in one place instead of being copied here
    ctx.log("  %s: update mode confirmed on %s (model %s)"
            % (tag, dev, model if model else "not reported — using flash_serial's default"))
    ctx.log("  %s: bootloader answered (model %s) — writing %s (%d B)"
            % (tag, model if model else "unreported, tool default",
               os.path.basename(binpath), os.path.getsize(binpath)))

    # -y is REQUIRED: flash_serial prompts on stdin, and a recipe has no stdin. Without it the tool
    # dies on EOFError after printing its banner, which reads exactly like a protocol failure.
    # Note: positionals first, options after. flash_serial splits argv with
    #     args = [a for a in argv[1:] if not a.startswith('-')]
    # so an option's VALUE also lands in the positional list. It reads args[0]=firmware and
    # args[1]=endpoint, which is only correct while both real positionals come before any option —
    # inserting "--model X" ahead of `dev` makes X the endpoint. Keep binpath and dev adjacent.
    cmd = ["python3", "-u", _lab("flash_serial.py"), binpath, dev]
    if model:
        cmd += ["--model", model]
    cmd += ["--hw", "V100", "-y"]
    rc, out = ctx.procs.run(cmd, timeout=900, label="flash_serial %s" % tag)
    with open(ctx.artifact("%s_flash.log" % tag), "w") as f:
        f.write(out or "")
    if rc is None or rc != 0:
        ctx.log("  %s: flash_serial rc=%s — see %s_flash.log" % (tag, rc, tag))
        return False

    # No step at the radio here: the install completes and the radio comes back running the new app by itself
    # (verified by its ring magic about a minute after the transfer, with nobody touching the radio), although
    # flash_serial.py's header says the image is only STAGED and needs a second PTT+PF1 boot.
    ctx.log("  %s: transfer complete — installing and rebooting on its own" % tag)
    return True


def _oracle_verify(ctx, B, magic, find=None, ringlen=0x40):
    """Read the iocap ring MAGIC back through the CPS window — the image's own signature.
    `ringlen` > 0x40 reads the WHOLE ring into oracle_ring.bin (TRIG=boot needs the full dump; the builder prints its
    readback length, e.g. 0x18ac). Default = the 64-byte header only.
    `find` identifies the device the same way the write did (default: the oracle by elimination)."""
    import benchlib as BL
    time.sleep(15)          # the app re-enumerates after the self-install
    # Identify the same way the write did. "First GD32" would happily read the ring through a
    # MONITOR sitting in update mode and report its (absent) magic as the oracle's.
    if find is None:
        find = lambda: BL.oracle_dfu_dev([B.TX_ID, B.RX_ID])
    dev2 = None
    for _ in range(24):
        dev2, _why = find()
        if dev2:
            break
        time.sleep(5)
    if dev2 is None:
        ctx.log("  oracle: no GD32 port — is it powered on and running the app?")
        return False
    ctx.log("  oracle: reading the ring through %s" % dev2)
    outbin = ctx.artifact("oracle_ring.bin")
    ok, last = BL.cps_read(dev2, 0x07000000, max(0x40, ringlen), outbin)
    if not ok:
        ctx.log("  oracle: ring read failed: %s" % " ".join((last or "").split())[:160])
        return False
    head = open(outbin, "rb").read(4)
    got = "%08x" % int.from_bytes(head, "little")
    if got != magic:
        ctx.log("  oracle: *** RING MAGIC %s, wanted %s — the image on it is NOT this build ***"
                % (got, magic))
        return False
    ctx.log("  oracle: VERIFIED ring magic %s" % got)
    ctx.record(rx_required=False, radio="oracle", action="flash", build=magic, relayed=1, verified=True)
    return True


def _oracle_resume(ctx, B):
    """Clear the iocap ring's `frozen` flag: ONE CPS read of ARM_OFF (0x0700F000), the image's arm hook
    (build_sctcap_d878_iocap.py). Capture restarts from where it stopped; read the ring later with
    step=verify. No write, no reboot."""
    import benchlib as BL
    dev, _why = BL.oracle_dfu_dev([B.TX_ID, B.RX_ID])
    if not dev:
        ctx.log("  oracle: no GD32 port — is it powered on and running the app?")
        return False
    ok, last = BL.cps_read(dev, 0x0700F000, 0xF0, ctx.artifact("arm_read.bin"))   # length = arm window in SECONDS; ONE CPS block (<=255 B) — a split read lands its 2nd block on another offset = disarm+FREEZE (iocap_stream.py B8)
    if not ok:
        ctx.log("  oracle: arm read failed: %s" % " ".join((last or "").split())[:160])
        return False
    ctx.log("  oracle: ring RESUMED (arm read of 0x0700F000 on %s) — capture is live until the next CPS read" % dev)
    return True


def _verified_db():
    """<bench directory>/.verified_stamps: one build stamp per line, each a build proven on a radio."""
    return _lab(".verified_stamps")


def _verified_stamps():
    try:
        with open(_verified_db(), encoding="utf-8") as fh:
            return {l.strip() for l in fh if l.strip()}
    except OSError:
        return set()


def _mark_verified(stamp):
    try:
        with open(_verified_db(), "a", encoding="utf-8") as fh:
            fh.write(stamp + "\n")
    except OSError:
        pass


def _canary_guard(ctx, who, stamp, args):
    """One canary first: never both radios with an unverified build.

    A firmware change can pass review and every build gate and still leave a radio that does not enumerate again;
    flashed to BOTH radios at once, that loses the whole bench in one command, when a healthy radio could have been
    the canary. The guard does not depend on any cause, which is the point: an unverified build may not take out
    every radio at once whatever the mechanism turns out to be.

    Note: no stamp in .verified_stamps matches a current build (the history was rewritten, which changed every commit
    hash), so this guard refuses `who=monitors` for every current build until one is re-verified: the SAFE direction,
    deliberately left alone.

    A build that has never run on hardware may not go to every radio at once. Flash ONE, let it prove
    itself, then flash the rest. `both=1` overrides for a build you are certain of (e.g. re-flashing a
    known-good image to recover), and says so in the log.
    """
    if who != "monitors":
        return True
    if stamp in _verified_stamps():
        ctx.log("  canary: %s has been verified on hardware before — flashing both is allowed." % stamp)
        return True
    if args.get("both"):
        ctx.log("  ⚠ canary OVERRIDDEN (both=1): flashing an UNVERIFIED build to every radio at once. "
                "This is how a whole bench can be lost in one command.")
        return True
    ctx.log("  ⛔ REFUSED: %s has never been verified on hardware, and who=monitors would flash EVERY "
            "radio at once." % stamp)
    ctx.log("     Flash ONE first:  benchctl.py run flash who=tx  bin=... stamp=%s" % stamp)
    ctx.log("     then the others, one at a time:  who=rx (and who=m2 ... for any further member)  stamp=%s" % stamp)
    ctx.log("     A build that has never run on hardware must not take out the bench in one command.")
    ctx.log("     Override with both=1 only for an image you KNOW is good (e.g. a recovery reflash).")
    return False


def _targets(B, who):
    """who= -> the monitor radios a self-flash writes, or None for a name that is not one: tx, rx or m<i> (one radio, by
    its run-log tag), monitors (every member of the bench: the radios of one net update together)."""
    if who == "monitors":
        return list(B.bench_serials())
    tags = dict(B.bench_ids())
    return [tags[who]] if who in tags else None


def run(ctx, args):
    if not _canary_guard(ctx, args.get("who", "monitors"), args.get("stamp", ""), args):
        return 2
    import benchctl as B
    who = args.get("who", "monitors")
    binpath = os.path.expanduser(args.get("bin", os.path.join(B.HOME, "monitor.bin")))
    stamp = args.get("stamp", "")
    magic = args.get("magic", "a11846c5")

    if not (who == "oracle" and args.get("step") in ("verify", "resume")) and not os.path.exists(binpath):
        ctx.log("no such image: %s" % binpath)
        return 1

    if who == "new":
        # A UNIT SWAP: a radio that is NOT yet one of ours (no monitor, held in the GD32 bootloader) takes the monitor
        # so it can stand in for a radio under test. It is found as the ONE GD32 in update mode (see below), never by
        # port. After the write the radio enumerates with its OWN monitor id, which no file knows yet, so it is
        # DISCOVERED (a CICADA monitor by-id that is not tx/rx), then verified by stamp.
        import glob as _g
        import benchlib as BL
        stamp = args.get("stamp", "")
        if not stamp or "*" in stamp:
            ctx.log("who=new needs a CLEAN stamp= (commit, rebuild) — got %r" % stamp); return 1
        known = set(B.bench_serials())
        # Not by port: elimination by remembered USB port (oracle_dfu_dev) can pick the STOCK ORACLE when the new radio
        # is plugged into a retired radio's old port, so elimination excludes it and leaves the oracle as the "only"
        # candidate. For a swap the identity is what the person at the bench physically controls (WHICH radio is in
        # update mode), so probe every GD32 (read-only) and require EXACTLY ONE in update mode.
        gd = [d for d in sorted(_g.glob("/dev/ttyACM*")) if "GD32Microelectronics" in BL._udev(d)]
        upd = []
        for d in gd:
            pr = subprocess.run(["python3", _lab("flash_serial.py"), "--probe", d],
                                capture_output=True, text=True, timeout=90)
            txt = (pr.stdout or "") + (pr.stderr or "")
            inupd = pr.returncode == 0 and "update-mode handshake OK" in txt
            ctx.log("  new: probe %s (%s): %s" % (d, BL.usb_port_of(d), "UPDATE MODE" if inupd
                    else " ".join(txt.split())[:90]))
            if inupd:
                upd.append(d)
        if len(upd) != 1:
            ctx.log("  new: %d GD32 radios are in update mode (need exactly 1) — refusing rather than guessing"
                    % len(upd)); return 1
        dev = upd[0]
        def _monitors():
            return {os.path.basename(x).split("CICADA_D868_Monitor_")[1].split("-")[0]
                    for x in _g.glob("/dev/serial/by-id/usb-CICADA_D868_Monitor_*")}
        before = _monitors()
        ctx.log("  new: the ONE radio in update mode is %s (%s); writing MONITOR %s, expecting build %s"
                % (dev, BL.usb_port_of(dev), os.path.basename(binpath), stamp))
        if not _bootloader_write(ctx, binpath, "new", dev):
            return 1
        sid = None
        for _ in range(24):
            time.sleep(5)
            fresh = _monitors() - before - known
            if len(fresh) == 1:
                sid = fresh.pop(); break
            if len(fresh) > 1:
                ctx.log("  new: %d unknown monitors appeared %s — cannot tell which is this radio" % (len(fresh), sorted(fresh)))
                return 1
        if sid is None:
            ctx.log("  new: no new monitor enumerated within 120 s after the write"); return 1
        ctx.log("  new: the radio now runs the monitor as %s (About: R-%s) — add it to the site's radios and members, or "
                "use DMR_TX_ID/DMR_RX_ID=%s for a role" % (sid, sid[-4:].lower(), sid))
        return 0 if _verify_stamp(ctx, B, sid, stamp) else 1
    if who == "oracle":
        if args.get("step", "write") == "verify":
            return 0 if _oracle_verify(ctx, B, magic, ringlen=int(args.get("ringlen", "0x40"), 0)) else 1
        if args.get("step") == "resume":
            return 0 if _oracle_resume(ctx, B) else 1
        return 0 if _oracle_flash(ctx, B, binpath, magic) else 1

    stock = who == "recover" and args.get("stock") == "1"
    # Warning: a stock image destroys the persisted state. It is ~936 KB from 0x08004000 and so overwrites internal
    # flash 0x08078000-0x0807BFFF: channels, radio id, radio config (incl. the AES root seed), prefs, bandplan AND the
    # v3 IV lease (over counter + role). Losing the lease with the same seed re-opens keystream reuse; the radio comes
    # back MODE OFF, role 0/0, over=0. So this refuses unless the caller acknowledges it, and after restoring the
    # monitor you MUST rotate benchlib.SEED and run `benchctl run provision`.
    if stock and args.get("ack") != "wipes-config":
        ctx.log("⛔ REFUSED: who=recover stock=1 overwrites the monitor's config + v3 IV-lease pages")
        ctx.log("   (0x08078000-0x0807BFFF). Re-run with ack=wipes-config, then afterwards restore the")
        ctx.log("   monitor, rotate benchlib.SEED and run `benchctl run provision`.")
        return 1
    if not stamp and not stock:
        ctx.log("stamp= is REQUIRED. Without it this cannot tell a flash that took from one that")
        ctx.log("did not, which is the whole point of the recipe.")
        return 1
    if "*" in stamp:
        ctx.log("stamp %s is DIRTY. A dirty-tree build cannot be traced to a commit — commit," % stamp)
        ctx.log("rebuild, then flash. (CLAUDE.md: commit every compile.)")
        return 1

    if who == "recover":
        # A radio whose self-flash died leaves the app region incomplete, so the app never starts and
        # the GD32 bootloader keeps the USB port. `dfu` cannot reach it (there is no app to run the
        # command) and a power-cycle does NOT clear it — it comes back in the bootloader every time.
        # The bootloader is then the only way in. This is a real repair, not a workaround: it is the
        # same writer the oracle path uses, proven by the same `id` stamp read-back as a normal flash.
        tgt = args.get("target", "")
        sid = {"tx": B.TX_ID, "rx": B.RX_ID}.get(tgt)
        if sid is None:
            ctx.log("who=recover needs target=tx|rx. The bootloader enumerates with a FIXED serial")
            ctx.log("(000000010000) and cannot say which radio it is, so naming the target is what")
            ctx.log("makes the stamp verify afterwards mean anything.")
            return 1
        if B.resolve(sid) is not None:
            ctx.log("%s is enumerated and running its app — it does not need recovering." % sid)
            ctx.log("Use who=%s, which goes over the app's own `dfu` and needs no button-holding." % tgt)
            return 1
        import benchlib as BL
        dev, why = BL.dfu_dev_for(sid)
        if dev is None:
            ctx.log("cannot identify %s on the bus — %s" % (sid, why))
            ctx.log("Refusing rather than guessing. Every radio in update mode reports the SAME")
            ctx.log("bootloader serial 000000010000, so a radio is identified by the USB PORT it is")
            ctx.log("plugged into; writing to 'the first GD32 port' could hit the other monitor or")
            ctx.log("the oracle.")
            return 1
        ctx.log("recovering %s on %s (port %s) with %s, expecting %s"
                % (sid, dev, BL.usb_port_of(dev), os.path.basename(binpath),
                   ("STOCK ring magic " + magic) if stock else ("build " + stamp)))
        if not _bootloader_write(ctx, binpath, "recover", dev):
            return 1
        if stock:
            return 0 if _oracle_verify(ctx, B, magic, find=lambda: BL.dfu_dev_for(sid)) else 1
        return 0 if _verify_stamp(ctx, B, sid, stamp) else 1

    targets = _targets(B, who)
    if targets is None:
        ctx.log("who= must be tx, rx, m<i> (a member: %s), monitors, oracle, recover or new (got %r)"
                % (" ".join(t for t, _ in B.bench_ids()), who))
        return 1

    ctx.log("flashing %s with %s, expecting build %s"
            % (", ".join(targets), os.path.basename(binpath), stamp))
    okall = True
    for sid in targets:
        if not _monitor_flash(ctx, B, sid, binpath, stamp):
            okall = False
    ctx.log("")
    ctx.log("FLASH %s" % ("OK — every target verified" if okall else "INCOMPLETE — see above"))
    return 0 if okall else 1


def boot_faults(B, sid, _sleep=time.sleep):
    """THE boot-fault read: wait until the boot is BOOT_WINDOW_S old, then (count, last) from `fault` — count None =
    unreadable. One implementation for the flash boot check and bootarm (R-S5)."""
    import _common as C
    m = C.UPTIME.search(B.mon(sid, "uptime", read_secs=6) or "")
    if m and int(m.group(1)) < BOOT_WINDOW_S:
        _sleep(BOOT_WINDOW_S - int(m.group(1)))
    return B.parse_faults(B.mon(sid, "fault", read_secs=10) or "")


def _boot_event_check(ctx, B, sid, _sleep=time.sleep, _capture=None):
    """Read `fault` once the flash boot is BOOT_WINDOW_S old; on any fault since boot, capture BOOT_EVENT_CMDS to
    bootevent_<sid>.txt BEFORE anything else touches the radio. Returns the count (None = unreadable, said so)."""
    if _capture is None:
        import con
        _capture = con.capture
    n, last = boot_faults(B, sid, _sleep)
    if n is None:
        ctx.log("  %s: boot check — `fault` UNREADABLE (not zero)" % sid)
        return None
    if n == 0:
        ctx.log("  %s: boot check — 0 faults since the flash boot" % sid)
        return 0
    path, _ = _capture(ctx, sid, BOOT_EVENT_CMDS, 60, 8, "bootevent_%s.txt" % sid)
    ctx.log("  ⚠ %s: %d FAULT(S) SINCE THE FLASH BOOT (last=%s) — the silent-SCT shape if E-0102 codec / E-0202 SCT." % (sid, n, last))
    ctx.log("     Tape + HPI ring + log + boot steps saved BEFORE any reboot -> %s" % path)
    ctx.log("     Its codec may be dead for this whole boot: do NOT measure on it until `benchctl run con who=%s reboot=1 cmd=id`."
            % ("tx" if sid == B.TX_ID else "rx" if sid == B.RX_ID else sid))
    return n


def _selftest():
    """_boot_event_check on stub radios: clean boot = no capture; a fault = capture of every evidence command, in one
    session, before anything else; unreadable = None and no capture; a young boot waits out BOOT_WINDOW_S first."""
    import types
    # as selftest.py: the bench host (flat) or the repository (bench/, tools/)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[0:0] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
    import benchctl as BC                # the REAL parse_faults — a stand-in would be a second implementation (P1)
    bad = []
    class Ctx:
        def __init__(self): self.logs = []
        def log(self, m): self.logs.append(m)
    def mk(uptime, fault):
        replies = {"uptime": "uptime %d s" % uptime, "fault": fault}
        return types.SimpleNamespace(mon=lambda sid, c, read_secs=0: replies.get(c, ""), TX_ID="T", RX_ID="R",
                                     parse_faults=BC.parse_faults)
    caps, slept = [], []
    cap = lambda ctx, sid, cmds, secs, gap, name: (caps.append((sid, tuple(cmds), name)) or ("/x/" + name, ""))
    # clean boot
    c = Ctx(); n = _boot_event_check(c, mk(40, "faults this session: 0   last=-"), "T", _sleep=slept.append, _capture=cap)
    if n != 0 or caps or slept: bad.append("clean boot: n=%r caps=%r slept=%r" % (n, caps, slept))
    # a D event
    c = Ctx(); n = _boot_event_check(c, mk(40, "faults this session: 94   last=E-0102"), "T", _sleep=slept.append, _capture=cap)
    if n != 94 or len(caps) != 1 or caps[0][1] != BOOT_EVENT_CMDS or caps[0][2] != "bootevent_T.txt":
        bad.append("event: n=%r caps=%r" % (n, caps))
    if not any("do NOT measure" in l for l in c.logs) or not any("who=tx reboot=1" in l for l in c.logs):
        bad.append("event: the not-fit-to-measure warning is missing (%r)" % c.logs)
    for need in ("sct tape dump", "sct ring", "log", "fault"):
        if not any(x.startswith(need) for x in BOOT_EVENT_CMDS): bad.append("BOOT_EVENT_CMDS lacks %r" % need)
    # unreadable
    caps.clear(); c = Ctx(); n = _boot_event_check(c, mk(40, ""), "T", _sleep=slept.append, _capture=cap)
    if n is not None or caps or not any("UNREADABLE" in l for l in c.logs): bad.append("unreadable: n=%r caps=%r" % (n, caps))
    # a young boot waits the window out before reading
    slept.clear(); c = Ctx(); _boot_event_check(c, mk(7, "faults this session: 0   last=-"), "T", _sleep=slept.append, _capture=cap)
    if slept != [BOOT_WINDOW_S - 7]: bad.append("young boot: slept %r, want [%d]" % (slept, BOOT_WINDOW_S - 7))
    # who= on a three-member bench: monitors is EVERY member (the pair-only mapping it replaced leaves the third behind)
    fb = types.SimpleNamespace(bench_ids=lambda: [("tx", "T"), ("rx", "R"), ("m2", "M")], bench_serials=lambda: ["T", "R", "M"],
                               TX_ID="T", RX_ID="R")
    def targets_ok(fn):
        return fn(fb, "monitors") == ["T", "R", "M"] and fn(fb, "m2") == ["M"] and fn(fb, "rx") == ["R"] \
            and fn(fb, "m3") is None and fn(fb, "both") is None
    if not targets_ok(_targets):
        bad.append("who= targets on three members: monitors=%r m2=%r m3=%r" % (_targets(fb, "monitors"), _targets(fb, "m2"),
                                                                                _targets(fb, "m3")))
    if targets_ok(lambda B_, who: {"tx": [B_.TX_ID], "rx": [B_.RX_ID], "monitors": [B_.TX_ID, B_.RX_ID]}.get(who)):
        bad.append("who= targets: the check passes the pair-only mapping — it proves nothing")
    print("flash selftest:", "PASSED" if not bad else "FAILED %s" % bad)
    return 1 if bad else 0



if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)
